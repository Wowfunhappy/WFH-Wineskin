/*
 * Copyright 2023 Conor McCarthy for CodeWeavers
 * Copyright 2023-2024 Elizabeth Figura for CodeWeavers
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

#include "vkd3d_shader_private.h"
#include "vkd3d_types.h"
#include "wine/rbtree.h"

struct vsir_transformation_context
{
    enum vkd3d_result result;
    struct vsir_program *program;
    uint64_t config_flags;
    const struct vkd3d_shader_compile_info *compile_info;
    struct vkd3d_shader_message_context *message_context;
    struct vkd3d_shader_location null_location;
    uint32_t target_has_clz : 1;
    bool progress;
};

static void vsir_transformation_context_init(struct vsir_transformation_context *ctx,
        struct vsir_program *program, uint64_t config_flags, const struct vkd3d_shader_compile_info *compile_info,
        struct vkd3d_shader_message_context *message_context)
{
    *ctx = (struct vsir_transformation_context)
    {
        .result = VKD3D_OK,
        .program = program,
        .config_flags = config_flags,
        .compile_info = compile_info,
        .message_context = message_context,
        .null_location = {.source_name = compile_info->source_name},
    };

    switch (compile_info->target_type)
    {
        case VKD3D_SHADER_TARGET_MSL:
            ctx->target_has_clz = true;
            break;

        default:
            break;
    }
};

const char *vsir_data_type_get_name(enum vsir_data_type t, const char *error)
{
    static const char * const names[] =
    {
        [VSIR_DATA_BOOL     ] = "bool",
        [VSIR_DATA_F16      ] = "f16",
        [VSIR_DATA_F32      ] = "f32",
        [VSIR_DATA_F64      ] = "f64",
        [VSIR_DATA_I8       ] = "i8",
        [VSIR_DATA_I16      ] = "i16",
        [VSIR_DATA_I32      ] = "i32",
        [VSIR_DATA_I64      ] = "i64",
        [VSIR_DATA_U8       ] = "u8",
        [VSIR_DATA_U16      ] = "u16",
        [VSIR_DATA_U32      ] = "u32",
        [VSIR_DATA_U64      ] = "u64",
        [VSIR_DATA_SNORM    ] = "snorm",
        [VSIR_DATA_UNORM    ] = "unorm",
        [VSIR_DATA_OPAQUE   ] = "opaque",
        [VSIR_DATA_MIXED    ] = "mixed",
        [VSIR_DATA_CONTINUED] = "<continued>",
        [VSIR_DATA_UNUSED   ] = "<unused>",
    };

    if ((size_t)t < ARRAY_SIZE(names))
        return names[t] ? names[t] : error;

    return error;
}

const char *vsir_denorm_mode_get_name(enum vkd3d_shader_denormal_mode m, const char *error)
{
    static const char * const names[] =
    {
        [VKD3D_SHADER_DENORMAL_MODE_ANY]           = "any",
        [VKD3D_SHADER_DENORMAL_MODE_PRESERVE]      = "preserve",
        [VKD3D_SHADER_DENORMAL_MODE_FLUSH_TO_ZERO] = "ftz",
    };

    if ((size_t)m < ARRAY_SIZE(names))
        return names[m] ? names[m] : error;

    return error;
}

const char *vsir_dimension_get_name(enum vsir_dimension d, const char *error)
{
    static const char * const names[] =
    {
        [VSIR_DIMENSION_NONE]   = "none",
        [VSIR_DIMENSION_SCALAR] = "scalar",
        [VSIR_DIMENSION_VEC4]   = "vec4",
    };

    if ((size_t)d < ARRAY_SIZE(names))
        return names[d] ? names[d] : error;

    return error;
}

const char *vsir_register_type_get_name(enum vsir_register_type type, const char *error)
{
    static const char * const names[] =
    {
        [VSIR_REGISTER_ADDR              ] = "a",
        [VSIR_REGISTER_ATTROUT           ] = "oD",
        [VSIR_REGISTER_COLOROUT          ] = "oC",
        [VSIR_REGISTER_COMBINED_SAMPLER  ] = "s",
        [VSIR_REGISTER_CONST             ] = "c",
        [VSIR_REGISTER_CONSTBOOL         ] = "b",
        [VSIR_REGISTER_CONSTBUFFER       ] = "cb",
        [VSIR_REGISTER_CONSTINT          ] = "i",
        [VSIR_REGISTER_COVERAGE          ] = "vCoverage",
        [VSIR_REGISTER_DEPTHOUT          ] = "oDepth",
        [VSIR_REGISTER_DEPTHOUTGE        ] = "oDepthGE",
        [VSIR_REGISTER_DEPTHOUTLE        ] = "oDepthLE",
        [VSIR_REGISTER_FORKINSTID        ] = "vForkInstanceId",
        [VSIR_REGISTER_FUNCTIONBODY      ] = "fb",
        [VSIR_REGISTER_FUNCTIONPOINTER   ] = "fp",
        [VSIR_REGISTER_GROUPSHAREDMEM    ] = "g",
        [VSIR_REGISTER_GSINSTID          ] = "vGSInstanceID",
        [VSIR_REGISTER_IDXTEMP           ] = "x",
        [VSIR_REGISTER_IMMCONST          ] = "l",
        [VSIR_REGISTER_IMMCONST64        ] = "d",
        [VSIR_REGISTER_IMMCONSTBUFFER    ] = "icb",
        [VSIR_REGISTER_INCONTROLPOINT    ] = "vicp",
        [VSIR_REGISTER_INPUT             ] = "v",
        [VSIR_REGISTER_JOININSTID        ] = "vJoinInstanceId",
        [VSIR_REGISTER_LABEL             ] = "l",
        [VSIR_REGISTER_LOCALTHREADID     ] = "vThreadIDInGroup",
        [VSIR_REGISTER_LOCALTHREADINDEX  ] = "vThreadIDInGroupFlattened",
        [VSIR_REGISTER_LOOP              ] = "aL",
        [VSIR_REGISTER_NULL              ] = "null",
        [VSIR_REGISTER_OUTCONTROLPOINT   ] = "vocp",
        [VSIR_REGISTER_OUTPOINTID        ] = "vOutputControlPointID",
        [VSIR_REGISTER_OUTPUT            ] = "o",
        [VSIR_REGISTER_OUTSTENCILREF     ] = "oStencilRef",
        [VSIR_REGISTER_OUT_POINT_SIZE    ] = "oPts",
        [VSIR_REGISTER_PARAMETER         ] = "parameter",
        [VSIR_REGISTER_PATCHCONST        ] = "vpc",
        [VSIR_REGISTER_POINT_COORD       ] = "vPointCoord",
        [VSIR_REGISTER_PREDICATE         ] = "p",
        [VSIR_REGISTER_PRIMID            ] = "primID",
        [VSIR_REGISTER_RASTERIZER        ] = "rasterizer",
        [VSIR_REGISTER_RESOURCE          ] = "t",
        [VSIR_REGISTER_SAMPLEMASK        ] = "oMask",
        [VSIR_REGISTER_SAMPLER           ] = "s",
        [VSIR_REGISTER_SSA               ] = "sr",
        [VSIR_REGISTER_STREAM            ] = "m",
        [VSIR_REGISTER_TEMP              ] = "r",
        [VSIR_REGISTER_TESSCOORD         ] = "vDomainLocation",
        [VSIR_REGISTER_TEXCRDOUT         ] = "oT",
        [VSIR_REGISTER_TEXTURE           ] = "t",
        [VSIR_REGISTER_THREADGROUPID     ] = "vThreadGroupID",
        [VSIR_REGISTER_THREADID          ] = "vThreadID",
        [VSIR_REGISTER_UAV               ] = "u",
        [VSIR_REGISTER_UNDEF             ] = "undef",
        [VSIR_REGISTER_WAVELANECOUNT     ] = "vWaveLaneCount",
        [VSIR_REGISTER_WAVELANEINDEX     ] = "vWaveLaneIndex",
    };

    if ((uint32_t)type < ARRAY_SIZE(names) && names[type])
        return names[type];

    return error;
}

const char *vsir_opcode_get_name(enum vkd3d_shader_opcode op, const char *error)
{
    static const char * const names[] =
    {
        [VSIR_OP_ABS                             ] = "abs",
        [VSIR_OP_ACOS                            ] = "acos",
        [VSIR_OP_ADD                             ] = "add",
        [VSIR_OP_AND                             ] = "and",
        [VSIR_OP_ASIN                            ] = "asin",
        [VSIR_OP_ATAN                            ] = "atan",
        [VSIR_OP_ATOMIC_AND                      ] = "atomic_and",
        [VSIR_OP_ATOMIC_CMP_STORE                ] = "atomic_cmp_store",
        [VSIR_OP_ATOMIC_IADD                     ] = "atomic_iadd",
        [VSIR_OP_ATOMIC_IMAX                     ] = "atomic_imax",
        [VSIR_OP_ATOMIC_IMIN                     ] = "atomic_imin",
        [VSIR_OP_ATOMIC_OR                       ] = "atomic_or",
        [VSIR_OP_ATOMIC_UMAX                     ] = "atomic_umax",
        [VSIR_OP_ATOMIC_UMIN                     ] = "atomic_umin",
        [VSIR_OP_ATOMIC_XOR                      ] = "atomic_xor",
        [VSIR_OP_BEM                             ] = "bem",
        [VSIR_OP_BFI                             ] = "bfi",
        [VSIR_OP_BFREV                           ] = "bfrev",
        [VSIR_OP_BRANCH                          ] = "branch",
        [VSIR_OP_BREAK                           ] = "break",
        [VSIR_OP_BREAKC                          ] = "break",
        [VSIR_OP_BREAKP                          ] = "breakp",
        [VSIR_OP_BUFINFO                         ] = "bufinfo",
        [VSIR_OP_CALL                            ] = "call",
        [VSIR_OP_CALLNZ                          ] = "callnz",
        [VSIR_OP_CASE                            ] = "case",
        [VSIR_OP_CHECK_ACCESS_FULLY_MAPPED       ] = "check_access_fully_mapped",
        [VSIR_OP_CMP                             ] = "cmp",
        [VSIR_OP_CND                             ] = "cnd",
        [VSIR_OP_COS                             ] = "cos",
        [VSIR_OP_CONTINUE                        ] = "continue",
        [VSIR_OP_CONTINUEP                       ] = "continuec",
        [VSIR_OP_COUNTBITS                       ] = "countbits",
        [VSIR_OP_CRS                             ] = "crs",
        [VSIR_OP_CUT                             ] = "cut",
        [VSIR_OP_CUT_STREAM                      ] = "cut_stream",
        [VSIR_OP_DADD                            ] = "dadd",
        [VSIR_OP_DCL                             ] = "dcl",
        [VSIR_OP_DCL_CONSTANT_BUFFER             ] = "dcl_constantBuffer",
        [VSIR_OP_DCL_FUNCTION_BODY               ] = "dcl_function_body",
        [VSIR_OP_DCL_FUNCTION_TABLE              ] = "dcl_function_table",
        [VSIR_OP_DCL_GLOBAL_FLAGS                ] = "dcl_globalFlags",
        [VSIR_OP_DCL_GS_INSTANCES                ] = "dcl_gs_instances",
        [VSIR_OP_DCL_HS_FORK_PHASE_INSTANCE_COUNT] = "dcl_hs_fork_phase_instance_count",
        [VSIR_OP_DCL_HS_JOIN_PHASE_INSTANCE_COUNT] = "dcl_hs_join_phase_instance_count",
        [VSIR_OP_DCL_HS_MAX_TESSFACTOR           ] = "dcl_hs_max_tessfactor",
        [VSIR_OP_DCL_IMMEDIATE_CONSTANT_BUFFER   ] = "dcl_immediateConstantBuffer",
        [VSIR_OP_DCL_INDEX_RANGE                 ] = "dcl_index_range",
        [VSIR_OP_DCL_INDEXABLE_TEMP              ] = "dcl_indexableTemp",
        [VSIR_OP_DCL_INPUT                       ] = "dcl_input",
        [VSIR_OP_DCL_INPUT_CONTROL_POINT_COUNT   ] = "dcl_input_control_point_count",
        [VSIR_OP_DCL_INPUT_PRIMITIVE             ] = "dcl_inputprimitive",
        [VSIR_OP_DCL_INPUT_PS                    ] = "dcl_input_ps",
        [VSIR_OP_DCL_INPUT_PS_SGV                ] = "dcl_input_ps_sgv",
        [VSIR_OP_DCL_INPUT_PS_SIV                ] = "dcl_input_ps_siv",
        [VSIR_OP_DCL_INPUT_SGV                   ] = "dcl_input_sgv",
        [VSIR_OP_DCL_INPUT_SIV                   ] = "dcl_input_siv",
        [VSIR_OP_DCL_INTERFACE                   ] = "dcl_interface",
        [VSIR_OP_DCL_OUTPUT                      ] = "dcl_output",
        [VSIR_OP_DCL_OUTPUT_CONTROL_POINT_COUNT  ] = "dcl_output_control_point_count",
        [VSIR_OP_DCL_OUTPUT_SGV                  ] = "dcl_output_sgv",
        [VSIR_OP_DCL_OUTPUT_SIV                  ] = "dcl_output_siv",
        [VSIR_OP_DCL_OUTPUT_TOPOLOGY             ] = "dcl_outputtopology",
        [VSIR_OP_DCL_RESOURCE_RAW                ] = "dcl_resource_raw",
        [VSIR_OP_DCL_RESOURCE_STRUCTURED         ] = "dcl_resource_structured",
        [VSIR_OP_DCL_SAMPLER                     ] = "dcl_sampler",
        [VSIR_OP_DCL_STREAM                      ] = "dcl_stream",
        [VSIR_OP_DCL_TEMPS                       ] = "dcl_temps",
        [VSIR_OP_DCL_TESSELLATOR_DOMAIN          ] = "dcl_tessellator_domain",
        [VSIR_OP_DCL_TESSELLATOR_OUTPUT_PRIMITIVE] = "dcl_tessellator_output_primitive",
        [VSIR_OP_DCL_TESSELLATOR_PARTITIONING    ] = "dcl_tessellator_partitioning",
        [VSIR_OP_DCL_TGSM_RAW                    ] = "dcl_tgsm_raw",
        [VSIR_OP_DCL_TGSM_STRUCTURED             ] = "dcl_tgsm_structured",
        [VSIR_OP_DCL_THREAD_GROUP                ] = "dcl_thread_group",
        [VSIR_OP_DCL_UAV_RAW                     ] = "dcl_uav_raw",
        [VSIR_OP_DCL_UAV_STRUCTURED              ] = "dcl_uav_structured",
        [VSIR_OP_DCL_UAV_TYPED                   ] = "dcl_uav_typed",
        [VSIR_OP_DCL_VERTICES_OUT                ] = "dcl_maxout",
        [VSIR_OP_DDIV                            ] = "ddiv",
        [VSIR_OP_DEF                             ] = "def",
        [VSIR_OP_DEFAULT                         ] = "default",
        [VSIR_OP_DEFB                            ] = "defb",
        [VSIR_OP_DEFI                            ] = "defi",
        [VSIR_OP_DEQO                            ] = "deq",
        [VSIR_OP_DFMA                            ] = "dfma",
        [VSIR_OP_DGEO                            ] = "dge",
        [VSIR_OP_DISCARD                         ] = "discard",
        [VSIR_OP_DIV                             ] = "div",
        [VSIR_OP_DLT                             ] = "dlt",
        [VSIR_OP_DMAX                            ] = "dmax",
        [VSIR_OP_DMIN                            ] = "dmin",
        [VSIR_OP_DMOV                            ] = "dmov",
        [VSIR_OP_DMOVC                           ] = "dmovc",
        [VSIR_OP_DMUL                            ] = "dmul",
        [VSIR_OP_DNE                             ] = "dne",
        [VSIR_OP_DP2                             ] = "dp2",
        [VSIR_OP_DP2ADD                          ] = "dp2add",
        [VSIR_OP_DP3                             ] = "dp3",
        [VSIR_OP_DP4                             ] = "dp4",
        [VSIR_OP_DRCP                            ] = "drcp",
        [VSIR_OP_DST                             ] = "dst",
        [VSIR_OP_DSX                             ] = "dsx",
        [VSIR_OP_DSX_COARSE                      ] = "deriv_rtx_coarse",
        [VSIR_OP_DSX_FINE                        ] = "deriv_rtx_fine",
        [VSIR_OP_DSY                             ] = "dsy",
        [VSIR_OP_DSY_COARSE                      ] = "deriv_rty_coarse",
        [VSIR_OP_DSY_FINE                        ] = "deriv_rty_fine",
        [VSIR_OP_DTOF                            ] = "dtof",
        [VSIR_OP_DTOI                            ] = "dtoi",
        [VSIR_OP_DTOU                            ] = "dtou",
        [VSIR_OP_ELSE                            ] = "else",
        [VSIR_OP_EMIT                            ] = "emit",
        [VSIR_OP_EMIT_STREAM                     ] = "emit_stream",
        [VSIR_OP_ENDIF                           ] = "endif",
        [VSIR_OP_ENDLOOP                         ] = "endloop",
        [VSIR_OP_ENDREP                          ] = "endrep",
        [VSIR_OP_ENDSWITCH                       ] = "endswitch",
        [VSIR_OP_EQO                             ] = "eq",
        [VSIR_OP_EQU                             ] = "eq_unord",
        [VSIR_OP_EVAL_CENTROID                   ] = "eval_centroid",
        [VSIR_OP_EVAL_SAMPLE_INDEX               ] = "eval_sample_index",
        [VSIR_OP_EVAL_SNAPPED                    ] = "eval_snapped", /* WINESKIN */
        [VSIR_OP_EXP                             ] = "exp",
        [VSIR_OP_EXPP                            ] = "expp",
        [VSIR_OP_F16TOF32                        ] = "f16tof32",
        [VSIR_OP_F32TOF16                        ] = "f32tof16",
        [VSIR_OP_FCALL                           ] = "fcall",
        [VSIR_OP_FIRSTBIT_HI                     ] = "firstbit_hi",
        [VSIR_OP_FIRSTBIT_LO                     ] = "firstbit_lo",
        [VSIR_OP_FIRSTBIT_SHI                    ] = "firstbit_shi",
        [VSIR_OP_FRC                             ] = "frc",
        [VSIR_OP_FREM                            ] = "frem",
        [VSIR_OP_FTOD                            ] = "ftod",
        [VSIR_OP_FTOI                            ] = "ftoi",
        [VSIR_OP_FTOU                            ] = "ftou",
        [VSIR_OP_GATHER4                         ] = "gather4",
        [VSIR_OP_GATHER4_C                       ] = "gather4_c",
        [VSIR_OP_GATHER4_C_S                     ] = "gather4_c_s",
        [VSIR_OP_GATHER4_PO                      ] = "gather4_po",
        [VSIR_OP_GATHER4_PO_C                    ] = "gather4_po_c",
        [VSIR_OP_GATHER4_PO_C_S                  ] = "gather4_po_c_s",
        [VSIR_OP_GATHER4_PO_S                    ] = "gather4_po_s",
        [VSIR_OP_GATHER4_S                       ] = "gather4_s",
        [VSIR_OP_GEO                             ] = "ge",
        [VSIR_OP_GEU                             ] = "ge_unord",
        [VSIR_OP_HCOS                            ] = "hcos",
        [VSIR_OP_HS_CONTROL_POINT_PHASE          ] = "hs_control_point_phase",
        [VSIR_OP_HS_DECLS                        ] = "hs_decls",
        [VSIR_OP_HS_FORK_PHASE                   ] = "hs_fork_phase",
        [VSIR_OP_HS_JOIN_PHASE                   ] = "hs_join_phase",
        [VSIR_OP_HSIN                            ] = "hsin",
        [VSIR_OP_HTAN                            ] = "htan",
        [VSIR_OP_IADD                            ] = "iadd",
        [VSIR_OP_IBFE                            ] = "ibfe",
        [VSIR_OP_IDIV                            ] = "idiv",
        [VSIR_OP_IEQ                             ] = "ieq",
        [VSIR_OP_IF                              ] = "if",
        [VSIR_OP_IFC                             ] = "if",
        [VSIR_OP_IGE                             ] = "ige",
        [VSIR_OP_ILOG2                           ] = "ilog2",
        [VSIR_OP_ILT                             ] = "ilt",
        [VSIR_OP_IMAD                            ] = "imad",
        [VSIR_OP_IMAX                            ] = "imax",
        [VSIR_OP_IMIN                            ] = "imin",
        [VSIR_OP_IMM_ATOMIC_ALLOC                ] = "imm_atomic_alloc",
        [VSIR_OP_IMM_ATOMIC_AND                  ] = "imm_atomic_and",
        [VSIR_OP_IMM_ATOMIC_CMP_EXCH             ] = "imm_atomic_cmp_exch",
        [VSIR_OP_IMM_ATOMIC_CONSUME              ] = "imm_atomic_consume",
        [VSIR_OP_IMM_ATOMIC_EXCH                 ] = "imm_atomic_exch",
        [VSIR_OP_IMM_ATOMIC_IADD                 ] = "imm_atomic_iadd",
        [VSIR_OP_IMM_ATOMIC_IMAX                 ] = "imm_atomic_imax",
        [VSIR_OP_IMM_ATOMIC_IMIN                 ] = "imm_atomic_imin",
        [VSIR_OP_IMM_ATOMIC_OR                   ] = "imm_atomic_or",
        [VSIR_OP_IMM_ATOMIC_UMAX                 ] = "imm_atomic_umax",
        [VSIR_OP_IMM_ATOMIC_UMIN                 ] = "imm_atomic_umin",
        [VSIR_OP_IMM_ATOMIC_XOR                  ] = "imm_atomic_xor",
        [VSIR_OP_IMUL                            ] = "imul",
        [VSIR_OP_IMUL_LOW                        ] = "imul_low",
        [VSIR_OP_INE                             ] = "ine",
        [VSIR_OP_INEG                            ] = "ineg",
        [VSIR_OP_IREM                            ] = "irem",
        [VSIR_OP_ISFINITE                        ] = "isfinite",
        [VSIR_OP_ISHL                            ] = "ishl",
        [VSIR_OP_ISHR                            ] = "ishr",
        [VSIR_OP_ISINF                           ] = "isinf",
        [VSIR_OP_ISNAN                           ] = "isnan",
        [VSIR_OP_ITOD                            ] = "itod",
        [VSIR_OP_ITOF                            ] = "itof",
        [VSIR_OP_ITOI                            ] = "itoi",
        [VSIR_OP_LABEL                           ] = "label",
        [VSIR_OP_LD                              ] = "ld",
        [VSIR_OP_LD2DMS                          ] = "ld2dms",
        [VSIR_OP_LD2DMS_S                        ] = "ld2dms_s",
        [VSIR_OP_LD_RAW                          ] = "ld_raw",
        [VSIR_OP_LD_RAW_S                        ] = "ld_raw_s",
        [VSIR_OP_LD_S                            ] = "ld_s",
        [VSIR_OP_LD_STRUCTURED                   ] = "ld_structured",
        [VSIR_OP_LD_STRUCTURED_S                 ] = "ld_structured_s",
        [VSIR_OP_LD_UAV_TYPED                    ] = "ld_uav_typed",
        [VSIR_OP_LD_UAV_TYPED_S                  ] = "ld_uav_typed_s",
        [VSIR_OP_LIT                             ] = "lit",
        [VSIR_OP_LOD                             ] = "lod",
        [VSIR_OP_LOG                             ] = "log",
        [VSIR_OP_LOGP                            ] = "logp",
        [VSIR_OP_LOOP                            ] = "loop",
        [VSIR_OP_LRP                             ] = "lrp",
        [VSIR_OP_LTO                             ] = "lt",
        [VSIR_OP_LTU                             ] = "lt_unord",
        [VSIR_OP_M3x2                            ] = "m3x2",
        [VSIR_OP_M3x3                            ] = "m3x3",
        [VSIR_OP_M3x4                            ] = "m3x4",
        [VSIR_OP_M4x3                            ] = "m4x3",
        [VSIR_OP_M4x4                            ] = "m4x4",
        [VSIR_OP_MAD                             ] = "mad",
        [VSIR_OP_MAX                             ] = "max",
        [VSIR_OP_MIN                             ] = "min",
        [VSIR_OP_MOV                             ] = "mov",
        [VSIR_OP_MOVA                            ] = "mova",
        [VSIR_OP_MOVC                            ] = "movc",
        [VSIR_OP_MSAD                            ] = "msad",
        [VSIR_OP_MUL                             ] = "mul",
        [VSIR_OP_NEG                             ] = "neg",
        [VSIR_OP_NEO                             ] = "ne_ord",
        [VSIR_OP_NEU                             ] = "ne",
        [VSIR_OP_NOP                             ] = "nop",
        [VSIR_OP_NOT                             ] = "not",
        [VSIR_OP_NRM                             ] = "nrm",
        [VSIR_OP_OR                              ] = "or",
        [VSIR_OP_ORD                             ] = "ord",
        [VSIR_OP_PHASE                           ] = "phase",
        [VSIR_OP_PHI                             ] = "phi",
        [VSIR_OP_POW                             ] = "pow",
        [VSIR_OP_QUAD_READ_ACROSS_D              ] = "quad_read_across_d",
        [VSIR_OP_QUAD_READ_ACROSS_X              ] = "quad_read_across_x",
        [VSIR_OP_QUAD_READ_ACROSS_Y              ] = "quad_read_across_y",
        [VSIR_OP_QUAD_READ_LANE_AT               ] = "quad_read_lane_at",
        [VSIR_OP_RCP                             ] = "rcp",
        [VSIR_OP_REP                             ] = "rep",
        [VSIR_OP_RESINFO                         ] = "resinfo",
        [VSIR_OP_RET                             ] = "ret",
        [VSIR_OP_RETP                            ] = "retp",
        [VSIR_OP_ROUND_NE                        ] = "round_ne",
        [VSIR_OP_ROUND_NI                        ] = "round_ni",
        [VSIR_OP_ROUND_PI                        ] = "round_pi",
        [VSIR_OP_ROUND_Z                         ] = "round_z",
        [VSIR_OP_RSQ                             ] = "rsq",
        [VSIR_OP_SAMPLE                          ] = "sample",
        [VSIR_OP_SAMPLE_B                        ] = "sample_b",
        [VSIR_OP_SAMPLE_B_CL_S                   ] = "sample_b_cl_s",
        [VSIR_OP_SAMPLE_C                        ] = "sample_c",
        [VSIR_OP_SAMPLE_C_CL_S                   ] = "sample_c_cl_s",
        [VSIR_OP_SAMPLE_C_LZ                     ] = "sample_c_lz",
        [VSIR_OP_SAMPLE_C_LZ_S                   ] = "sample_c_lz_s",
        [VSIR_OP_SAMPLE_CL_S                     ] = "sample_cl_s",
        [VSIR_OP_SAMPLE_GRAD                     ] = "sample_d",
        [VSIR_OP_SAMPLE_GRAD_CL_S                ] = "sample_d_cl_s",
        [VSIR_OP_SAMPLE_INFO                     ] = "sample_info",
        [VSIR_OP_SAMPLE_LOD                      ] = "sample_l",
        [VSIR_OP_SAMPLE_LOD_S                    ] = "sample_l_s",
        [VSIR_OP_SAMPLE_POS                      ] = "sample_pos",
        [VSIR_OP_SATURATE                        ] = "saturate",
        [VSIR_OP_SETP                            ] = "setp",
        [VSIR_OP_SGE                             ] = "sge",
        [VSIR_OP_SGN                             ] = "sgn",
        [VSIR_OP_SIN                             ] = "sin",
        [VSIR_OP_SINCOS                          ] = "sincos",
        [VSIR_OP_SLT                             ] = "slt",
        [VSIR_OP_SQRT                            ] = "sqrt",
        [VSIR_OP_STORE_RAW                       ] = "store_raw",
        [VSIR_OP_STORE_STRUCTURED                ] = "store_structured",
        [VSIR_OP_STORE_UAV_TYPED                 ] = "store_uav_typed",
        [VSIR_OP_SUB                             ] = "sub",
        [VSIR_OP_SWAPC                           ] = "swapc",
        [VSIR_OP_SWITCH                          ] = "switch",
        [VSIR_OP_SWITCH_MONOLITHIC               ] = "switch",
        [VSIR_OP_SYNC                            ] = "sync",
        [VSIR_OP_TAN                             ] = "tan",
        [VSIR_OP_TEX                             ] = "tex",
        [VSIR_OP_TEXBEM                          ] = "texbem",
        [VSIR_OP_TEXBEML                         ] = "texbeml",
        [VSIR_OP_TEXCOORD                        ] = "texcoord",
        [VSIR_OP_TEXCRD                          ] = "texcrd",
        [VSIR_OP_TEXDEPTH                        ] = "texdepth",
        [VSIR_OP_TEXDP3                          ] = "texdp3",
        [VSIR_OP_TEXDP3TEX                       ] = "texdp3tex",
        [VSIR_OP_TEXKILL                         ] = "texkill",
        [VSIR_OP_TEXLD                           ] = "texld",
        [VSIR_OP_TEXLDD                          ] = "texldd",
        [VSIR_OP_TEXLDL                          ] = "texldl",
        [VSIR_OP_TEXM3x2DEPTH                    ] = "texm3x2depth",
        [VSIR_OP_TEXM3x2PAD                      ] = "texm3x2pad",
        [VSIR_OP_TEXM3x2TEX                      ] = "texm3x2tex",
        [VSIR_OP_TEXM3x3                         ] = "texm3x3",
        [VSIR_OP_TEXM3x3DIFF                     ] = "texm3x3diff",
        [VSIR_OP_TEXM3x3PAD                      ] = "texm3x3pad",
        [VSIR_OP_TEXM3x3SPEC                     ] = "texm3x3spec",
        [VSIR_OP_TEXM3x3TEX                      ] = "texm3x3tex",
        [VSIR_OP_TEXM3x3VSPEC                    ] = "texm3x3vspec",
        [VSIR_OP_TEXREG2AR                       ] = "texreg2ar",
        [VSIR_OP_TEXREG2GB                       ] = "texreg2gb",
        [VSIR_OP_TEXREG2RGB                      ] = "texreg2rgb",
        [VSIR_OP_UBFE                            ] = "ubfe",
        [VSIR_OP_UDIV                            ] = "udiv",
        [VSIR_OP_UDIV_SIMPLE                     ] = "udiv_simple",
        [VSIR_OP_UGE                             ] = "uge",
        [VSIR_OP_ULOG2                           ] = "ulog2",
        [VSIR_OP_ULT                             ] = "ult",
        [VSIR_OP_UMAX                            ] = "umax",
        [VSIR_OP_UMIN                            ] = "umin",
        [VSIR_OP_UMUL                            ] = "umul",
        [VSIR_OP_UNO                             ] = "uno",
        [VSIR_OP_UREM                            ] = "urem",
        [VSIR_OP_USHR                            ] = "ushr",
        [VSIR_OP_UTOD                            ] = "utod",
        [VSIR_OP_UTOF                            ] = "utof",
        [VSIR_OP_UTOU                            ] = "utou",
        [VSIR_OP_WAVE_ACTIVE_ALL_EQUAL           ] = "wave_active_all_equal",
        [VSIR_OP_WAVE_ACTIVE_BALLOT              ] = "wave_active_ballot",
        [VSIR_OP_WAVE_ACTIVE_BIT_AND             ] = "wave_active_bit_and",
        [VSIR_OP_WAVE_ACTIVE_BIT_OR              ] = "wave_active_bit_or",
        [VSIR_OP_WAVE_ACTIVE_BIT_XOR             ] = "wave_active_bit_xor",
        [VSIR_OP_WAVE_ALL_BIT_COUNT              ] = "wave_all_bit_count",
        [VSIR_OP_WAVE_ALL_TRUE                   ] = "wave_all_true",
        [VSIR_OP_WAVE_ANY_TRUE                   ] = "wave_any_true",
        [VSIR_OP_WAVE_IS_FIRST_LANE              ] = "wave_is_first_lane",
        [VSIR_OP_WAVE_OP_ADD                     ] = "wave_op_add",
        [VSIR_OP_WAVE_OP_IMAX                    ] = "wave_op_imax",
        [VSIR_OP_WAVE_OP_IMIN                    ] = "wave_op_imin",
        [VSIR_OP_WAVE_OP_MAX                     ] = "wave_op_max",
        [VSIR_OP_WAVE_OP_MIN                     ] = "wave_op_min",
        [VSIR_OP_WAVE_OP_MUL                     ] = "wave_op_mul",
        [VSIR_OP_WAVE_OP_UMAX                    ] = "wave_op_umax",
        [VSIR_OP_WAVE_OP_UMIN                    ] = "wave_op_umin",
        [VSIR_OP_WAVE_PREFIX_BIT_COUNT           ] = "wave_prefix_bit_count",
        [VSIR_OP_WAVE_READ_LANE_AT               ] = "wave_read_lane_at",
        [VSIR_OP_WAVE_READ_LANE_FIRST            ] = "wave_read_lane_first",
        [VSIR_OP_XOR                             ] = "xor",
    };

    if ((uint32_t)op < ARRAY_SIZE(names))
        return names[op] ? names[op] : error;

    return error;
}

static struct vkd3d_shader_param_node *shader_param_allocator_node_create(
        struct vkd3d_shader_param_allocator *allocator)
{
    struct vkd3d_shader_param_node *node;

    if (!(node = vkd3d_malloc(offsetof(struct vkd3d_shader_param_node, param[allocator->count * allocator->stride]))))
        return NULL;
    node->next = NULL;

    return node;
}

static void shader_param_allocator_init(struct vkd3d_shader_param_allocator *allocator, size_t count, size_t stride)
{
    allocator->count = max(count, MAX_REG_OUTPUT);
    allocator->stride = stride;
    allocator->head = NULL;
    allocator->current = NULL;
    allocator->index = allocator->count;
}

static void shader_param_allocator_destroy(struct vkd3d_shader_param_allocator *allocator)
{
    struct vkd3d_shader_param_node *current = allocator->head;

    while (current)
    {
        struct vkd3d_shader_param_node *next = current->next;
        vkd3d_free(current);
        current = next;
    }
}

void *shader_param_allocator_get(struct vkd3d_shader_param_allocator *allocator, size_t count)
{
    void *params;

    if (!allocator->current || count > allocator->count - allocator->index)
    {
        struct vkd3d_shader_param_node *next;

        allocator->count = max(allocator->count, count);
        if (!(next = shader_param_allocator_node_create(allocator)))
            return NULL;
        if (allocator->current)
            allocator->current->next = next;
        else
            allocator->head = next;
        allocator->current = next;
        allocator->index = 0;
    }

    params = &allocator->current->param[allocator->index * allocator->stride];
    allocator->index += count;

    return params;
}

static bool shader_instruction_array_reserve(struct vkd3d_shader_instruction_array *array, size_t reserve)
{
    if (!vkd3d_array_reserve((void **)&array->elements, &array->capacity, reserve, sizeof(*array->elements)))
    {
        ERR("Failed to allocate instructions.\n");
        return false;
    }

    return true;
}

bool shader_instruction_array_insert_at(struct vkd3d_shader_instruction_array *array, size_t idx, size_t count)
{
    VKD3D_ASSERT(idx <= array->count);

    if (!shader_instruction_array_reserve(array, array->count + count))
        return false;

    memmove(&array->elements[idx + count], &array->elements[idx], (array->count - idx) * sizeof(*array->elements));
    memset(&array->elements[idx], 0, count * sizeof(*array->elements));
    array->count += count;

    return true;
}

struct vkd3d_shader_instruction *shader_instruction_array_append(struct vkd3d_shader_instruction_array *array)
{
    if (!shader_instruction_array_insert_at(array, array->count, 1))
        return NULL;

    return &array->elements[array->count - 1];
}

/* NOTE: This might be replaced by a single field in vsir_program at some point. */
static unsigned int vsir_program_get_idxtemp_count(struct vsir_program *program)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct vkd3d_shader_instruction *ins;
    size_t count = 0;

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        if (ins->opcode != VSIR_OP_DCL_INDEXABLE_TEMP)
            continue;
        if (count < ins->declaration.indexable_temp.register_idx + 1)
            count = ins->declaration.indexable_temp.register_idx + 1;
    }

    return count;
}

bool vsir_program_add_icb(struct vsir_program *program, struct vkd3d_shader_immediate_constant_buffer *icb)
{
    if (!vkd3d_array_reserve((void **)&program->icbs, &program->icb_capacity,
            program->icb_count + 1, sizeof(*program->icbs)))
        return false;

    program->icbs[program->icb_count++] = icb;

    return true;
}

static bool vsir_operand_clone_indirect_indices(struct vsir_operand *reg, struct vsir_program *program)
{
    size_t i;

    for (i = 0; i < reg->idx_count; ++i)
    {
        if (!reg->idx[i].rel_addr)
            continue;

        if (!(reg->idx[i].rel_addr = vsir_program_clone_src_operands(program, reg->idx[i].rel_addr, 1)))
            return false;
    }

    return true;
}

static struct vsir_dst_operand *vsir_program_clone_dst_operands(
        struct vsir_program *program, const struct vsir_dst_operand *operands, size_t count)
{
    struct vsir_dst_operand *ret;
    size_t i;

    if (!(ret = vsir_program_get_dst_operands(program, count)))
        return NULL;

    memcpy(ret, operands, count * sizeof(*operands));
    for (i = 0; i < count; ++i)
    {
        if (!vsir_operand_clone_indirect_indices(&ret[i].reg, program))
            return NULL;
    }

    return ret;
}

struct vsir_src_operand *vsir_program_clone_src_operands(
        struct vsir_program *program, const struct vsir_src_operand *operands, size_t count)
{
    struct vsir_src_operand *ret;
    size_t i;

    if (!(ret = vsir_program_get_src_operands(program, count)))
        return NULL;

    memcpy(ret, operands, count * sizeof(*operands));
    for (i = 0; i < count; ++i)
    {
        if (!vsir_operand_clone_indirect_indices(&ret[i].reg, program))
            return NULL;
    }

    return ret;
}

void shader_instruction_array_cleanup(struct vkd3d_shader_instruction_array *array)
{
    vkd3d_free(array->elements);
}

bool shader_instruction_array_init(struct vkd3d_shader_instruction_array *array, size_t reserve)
{
    memset(array, 0, sizeof(*array));

    return shader_instruction_array_reserve(array, reserve);
}

static int convert_parameter_info(const struct vkd3d_shader_compile_info *compile_info,
        unsigned int *ret_count, const struct vkd3d_shader_parameter1 **ret_parameters)
{
    const struct vkd3d_shader_spirv_target_info *spirv_info;
    struct vkd3d_shader_parameter1 *parameters;

    *ret_count = 0;
    *ret_parameters = NULL;

    if (!(spirv_info = vkd3d_find_struct(compile_info->next, SPIRV_TARGET_INFO)) || !spirv_info->parameter_count)
        return VKD3D_OK;

    if (!(parameters = vkd3d_calloc(spirv_info->parameter_count, sizeof(*parameters))))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    for (unsigned int i = 0; i < spirv_info->parameter_count; ++i)
    {
        const struct vkd3d_shader_parameter *src = &spirv_info->parameters[i];
        struct vkd3d_shader_parameter1 *dst = &parameters[i];

        dst->name = src->name;
        dst->type = src->type;
        dst->data_type = src->data_type;

        if (src->type == VKD3D_SHADER_PARAMETER_TYPE_IMMEDIATE_CONSTANT)
        {
            dst->u.immediate_constant.u.u32 = src->u.immediate_constant.u.u32;
        }
        else if (src->type == VKD3D_SHADER_PARAMETER_TYPE_SPECIALIZATION_CONSTANT)
        {
            dst->u.specialization_constant = src->u.specialization_constant;
        }
        else
        {
            ERR("Invalid parameter type %#x.\n", src->type);
            return VKD3D_ERROR_INVALID_ARGUMENT;
        }
    }

    *ret_count = spirv_info->parameter_count;
    *ret_parameters = parameters;

    return VKD3D_OK;
}

void vsir_compile_info_init(struct vsir_compile_info *vsir, const struct vkd3d_shader_compile_info *vkd3d)
{
    enum vkd3d_shader_compile_option_backward_compatibility compatibility_flags = 0;
    enum vkd3d_shader_compile_option_feature_flags features = 0;
    const struct vkd3d_shader_compile_option *option;
    unsigned int i;

    *vsir = (struct vsir_compile_info)
    {
        .formatting = VKD3D_SHADER_COMPILE_OPTION_FORMATTING_INDENT
                | VKD3D_SHADER_COMPILE_OPTION_FORMATTING_HEADER,
        .api_version = VKD3D_SHADER_API_VERSION_1_2,
        .write_tess_geom_point_size = true,
        .warn_implicit_truncation = true,
    };

    if (!vkd3d)
        goto done;

    for (i = 0; i < vkd3d->option_count; ++i)
    {
        option = &vkd3d->options[i];

        switch (option->name)
        {
            case VKD3D_SHADER_COMPILE_OPTION_STRIP_DEBUG:
                vsir->strip_debug = !!option->value;
                break;

            case VKD3D_SHADER_COMPILE_OPTION_BUFFER_UAV:
                if (option->value == VKD3D_SHADER_COMPILE_OPTION_BUFFER_UAV_STORAGE_TEXEL_BUFFER)
                    vsir->ssbo_uavs = false;
                else if (option->value == VKD3D_SHADER_COMPILE_OPTION_BUFFER_UAV_STORAGE_BUFFER)
                    vsir->ssbo_uavs = true;
                else
                    WARN("Ignoring unrecognised value %#x for option %#x.\n", option->value, option->name);
                break;

            case VKD3D_SHADER_COMPILE_OPTION_FORMATTING:
                vsir->formatting = option->value;
                break;

            case VKD3D_SHADER_COMPILE_OPTION_API_VERSION:
                vsir->api_version = option->value;
                break;

            case VKD3D_SHADER_COMPILE_OPTION_TYPED_UAV:
                if (option->value == VKD3D_SHADER_COMPILE_OPTION_TYPED_UAV_READ_FORMAT_R32)
                    vsir->uav_read_without_format = false;
                else if (option->value == VKD3D_SHADER_COMPILE_OPTION_TYPED_UAV_READ_FORMAT_UNKNOWN)
                    vsir->uav_read_without_format = true;
                else
                    WARN("Ignoring unrecognised value %#x for option %#x.\n", option->value, option->name);
                break;

            case VKD3D_SHADER_COMPILE_OPTION_WRITE_TESS_GEOM_POINT_SIZE:
                vsir->write_tess_geom_point_size = !!option->value;
                break;

            case VKD3D_SHADER_COMPILE_OPTION_PACK_MATRIX_ORDER:
                if (option->value == VKD3D_SHADER_COMPILE_OPTION_PACK_MATRIX_ROW_MAJOR
                        || option->value == VKD3D_SHADER_COMPILE_OPTION_PACK_MATRIX_COLUMN_MAJOR)
                    vsir->matrix_majority = option->value;
                else
                    WARN("Ignoring unrecognised value %#x for option %#x.\n", option->value, option->name);
                break;

            case VKD3D_SHADER_COMPILE_OPTION_BACKWARD_COMPATIBILITY:
                compatibility_flags = option->value;
                break;

            case VKD3D_SHADER_COMPILE_OPTION_FRAGMENT_COORDINATE_ORIGIN:
                if (option->value == VKD3D_SHADER_COMPILE_OPTION_FRAGMENT_COORDINATE_ORIGIN_UPPER_LEFT)
                    vsir->fragment_origin_lower_left = false;
                else if (option->value == VKD3D_SHADER_COMPILE_OPTION_FRAGMENT_COORDINATE_ORIGIN_LOWER_LEFT)
                    vsir->fragment_origin_lower_left = true;
                else
                    WARN("Ignoring unrecognised value %#x for option %#x.\n", option->value, option->name);
                break;

            case VKD3D_SHADER_COMPILE_OPTION_FEATURE:
                features = option->value;
                break;

            case VKD3D_SHADER_COMPILE_OPTION_CHILD_EFFECT:
                vsir->child_effect = !!option->value;
                break;

            case VKD3D_SHADER_COMPILE_OPTION_WARN_IMPLICIT_TRUNCATION:
                vsir->warn_implicit_truncation = !!option->value;
                break;

            case VKD3D_SHADER_COMPILE_OPTION_INCLUDE_EMPTY_BUFFERS_IN_EFFECTS:
                vsir->include_empty_buffers = !!option->value;
                break;

            case VKD3D_SHADER_COMPILE_OPTION_DENORMAL_MODE_F16:
                vsir->denormal_mode_override_f16 = true;
                vsir->denormal_mode_f16 = option->value;
                break;

            case VKD3D_SHADER_COMPILE_OPTION_DENORMAL_MODE_F32:
                vsir->denormal_mode_override_f32 = true;
                vsir->denormal_mode_f32 = option->value;
                break;

            case VKD3D_SHADER_COMPILE_OPTION_DENORMAL_MODE_F64:
                vsir->denormal_mode_override_f64 = true;
                vsir->denormal_mode_f64 = option->value;
                break;

            default:
                WARN("Ignoring unrecognised option %#x with value %#x.\n", option->name, option->value);
                break;
        }
    }

done:
    if (compatibility_flags & VKD3D_SHADER_COMPILE_OPTION_BACKCOMPAT_MAP_SEMANTIC_NAMES)
        vsir->map_semantic_names = true;
    if (compatibility_flags & VKD3D_SHADER_COMPILE_OPTION_DOUBLE_AS_FLOAT_ALIAS)
        vsir->double_as_float_alias = true;
    if (compatibility_flags & VKD3D_SHADER_COMPILE_OPTION_CONST_GLOBAL_UNIFORMS)
        vsir->const_global_uniforms = true;
    if (compatibility_flags & VKD3D_SHADER_COMPILE_OPTION_BACKCOMPAT_ALLOW_HALF_GLOBALS)
        vsir->allow_half_globals = true;

    if (features & VKD3D_SHADER_COMPILE_OPTION_FEATURE_INT64)
        vsir->feature_int64 = true;
    if (features & VKD3D_SHADER_COMPILE_OPTION_FEATURE_FLOAT64 || vsir->api_version <= VKD3D_SHADER_API_VERSION_1_10)
        vsir->feature_float64 = true;
    if (features & VKD3D_SHADER_COMPILE_OPTION_FEATURE_WAVE_OPS)
        vsir->feature_wave_ops = true;
    if (features & VKD3D_SHADER_COMPILE_OPTION_FEATURE_ZERO_INITIALIZE_WORKGROUP_MEMORY)
        vsir->feature_zero_init_tgsm = true;

    if (vsir->api_version <= VKD3D_SHADER_API_VERSION_1_19)
    {
        if (!vsir->denormal_mode_override_f16)
        {
            vsir->denormal_mode_override_f16 = true;
            vsir->denormal_mode_f16 = VKD3D_SHADER_DENORMAL_MODE_ANY;
        }
        if (!vsir->denormal_mode_override_f32)
        {
            vsir->denormal_mode_override_f32 = true;
            vsir->denormal_mode_f32 = VKD3D_SHADER_DENORMAL_MODE_ANY;
        }
        if (!vsir->denormal_mode_override_f64)
        {
            vsir->denormal_mode_override_f64 = true;
            vsir->denormal_mode_f64 = VKD3D_SHADER_DENORMAL_MODE_ANY;
        }
    }
}

bool vsir_program_init(struct vsir_program *program, const struct vkd3d_shader_compile_info *compile_info,
        const struct vkd3d_shader_version *version, unsigned int reserve, enum vsir_control_flow_type cf_type,
        enum vsir_normalisation_level normalisation_level)
{
    memset(program, 0, sizeof(*program));

    if (compile_info)
    {
        const struct vkd3d_shader_parameter_info *parameter_info;

        if ((parameter_info = vkd3d_find_struct(compile_info->next, PARAMETER_INFO)))
        {
            program->parameter_count = parameter_info->parameter_count;
            program->parameters = parameter_info->parameters;
        }
        else
        {
            if (convert_parameter_info(compile_info, &program->parameter_count, &program->parameters) < 0)
                return false;
            program->free_parameters = true;
        }
    }

    program->shader_version = *version;
    program->cf_type = cf_type;
    program->normalisation_level = normalisation_level;

    /* Size the parameter initial allocations so they are large enough for most shaders. The
     * code path for chained allocations will be tested if a few shaders need to use it. */
    shader_param_allocator_init(&program->dst_operands, reserve - reserve / 8u, sizeof(struct vsir_dst_operand));
    shader_param_allocator_init(&program->src_operands, reserve * 2u, sizeof(struct vsir_src_operand));
    if (!shader_instruction_array_init(&program->instructions, reserve))
    {
        if (program->free_parameters)
            vkd3d_free((void *)program->parameters);
        return false;
    }

    vkd3d_shader_source_list_init(&program->source_files);

    return true;
}

void vsir_program_cleanup(struct vsir_program *program)
{
    size_t i;

    if (program->free_parameters)
        vkd3d_free((void *)program->parameters);
    for (i = 0; i < program->block_name_count; ++i)
        vkd3d_free((void *)program->block_names[i]);
    vkd3d_free(program->block_names);
    vkd3d_shader_source_list_cleanup(&program->source_files);
    shader_instruction_array_cleanup(&program->instructions);
    vsir_signature_cleanup(&program->input_signature);
    vsir_signature_cleanup(&program->output_signature);
    vsir_signature_cleanup(&program->patch_constant_signature);
    vkd3d_free(program->tgsms);
    vsir_descriptor_info_cleanup(&program->descriptors);
    shader_param_allocator_destroy(&program->src_operands);
    shader_param_allocator_destroy(&program->dst_operands);
    for (i = 0; i < program->icb_count; ++i)
    {
        vkd3d_free(program->icbs[i]);
    }
    vkd3d_free(program->icbs);
}

const struct vkd3d_shader_parameter1 *vsir_program_get_parameter(
        const struct vsir_program *program, enum vkd3d_shader_parameter_name name)
{
    for (unsigned int i = 0; i < program->parameter_count; ++i)
    {
        if (program->parameters[i].name == name)
            return &program->parameters[i];
    }

    return NULL;
}

static struct vsir_signature_element *vsir_signature_find_element_by_name(
        const struct vsir_signature *signature, const char *semantic_name, unsigned int semantic_index)
{
    for (unsigned int i = 0; i < signature->element_count; ++i)
    {
        if (!ascii_strcasecmp(signature->elements[i].semantic_name, semantic_name)
                && signature->elements[i].semantic_index == semantic_index)
            return &signature->elements[i];
    }

    return NULL;
}

bool vsir_signature_find_sysval(const struct vsir_signature *signature,
        enum vkd3d_shader_sysval_semantic sysval, unsigned int semantic_index, unsigned int *element_index)
{
    const struct vsir_signature_element *e;
    unsigned int i;

    for (i = 0; i < signature->element_count; ++i)
    {
        e = &signature->elements[i];
        if (e->sysval_semantic == sysval && e->semantic_index == semantic_index)
        {
            *element_index = i;
            return true;
        }
    }

    return false;
}

unsigned int vsir_signature_next_location(const struct vsir_signature *signature)
{
    unsigned int i, max_row;

    if (!signature)
        return 0;

    for (i = 0, max_row = 0; i < signature->element_count; ++i)
    {
        max_row = max(max_row, signature->elements[i].register_index + signature->elements[i].register_count);
    }

    return max_row;
}

struct vsir_descriptor *vsir_program_add_descriptor(struct vsir_program *program,
        enum vkd3d_shader_descriptor_type type, unsigned int register_id, const struct vsir_register_range *range,
        enum vkd3d_shader_resource_type resource_type, enum vsir_data_type resource_data_type)
{
    struct vsir_descriptor_info *info = &program->descriptors;
    struct vsir_descriptor *d;

    if (!info)
        return NULL;

    if (!vkd3d_array_reserve((void **)&info->descriptors, &info->capacity,
            info->count + 1, sizeof(*info->descriptors)))
    {
        ERR("Failed to allocate descriptor info.\n");
        return NULL;
    }

    d = &info->descriptors[info->count];
    memset(d, 0, sizeof(*d));
    d->type = type;
    d->register_id = register_id;
    d->register_space = range->space;
    d->register_index = range->first;
    d->resource_type = resource_type;
    d->resource_data_type = resource_data_type;
    d->count = (range->last == ~0u) ? ~0u : range->last - range->first + 1;
    ++info->count;

    return d;
}

struct vsir_tgsm *vsir_program_add_tgsm(struct vsir_program *program,
        unsigned int register_id, size_t byte_count, size_t stride)
{
    struct vsir_tgsm *t;

    if (!vkd3d_array_reserve((void **)&program->tgsms, &program->tgsm_capacity,
            program->tgsm_count + 1, sizeof(*program->tgsms)))
    {
        ERR("Failed to allocate tgsm info.\n");
        return NULL;
    }

    t = &program->tgsms[program->tgsm_count++];
    *t = (struct vsir_tgsm)
    {
        .id = register_id,
        .byte_count = byte_count,
        .structure_stride = stride,
    };

    return t;
}

struct vsir_tgsm *vsir_program_find_tgsm(struct vsir_program *program, unsigned int register_id)
{
    size_t i;

    for (i = 0; i < program->tgsm_count; ++i)
    {
        if (program->tgsms[i].id == register_id)
            return &program->tgsms[i];
    }

    return NULL;
}

const char *debug_vsir_writemask(unsigned int writemask)
{
    static const char components[] = {'x', 'y', 'z', 'w'};
    char string[5];
    unsigned int i = 0, pos = 0;

    VKD3D_ASSERT(!(writemask & ~VKD3DSP_WRITEMASK_ALL));

    while (writemask)
    {
        if (writemask & 1)
            string[pos++] = components[i];
        writemask >>= 1;
        i++;
    }
    string[pos] = '\0';
    return vkd3d_dbg_sprintf(".%s", string);
}

static unsigned int vsir_combine_write_masks(unsigned int first, unsigned int second)
{
    unsigned int ret = 0, j = 0;

    for (unsigned int i = 0; i < VKD3D_VEC4_SIZE; ++i)
    {
        if (first & (1u << i))
        {
            if (second & (1u << j++))
                ret |= (1u << i);
        }
    }

    return ret;
}

static uint32_t vsir_combine_swizzles(uint32_t first, uint32_t second)
{
    uint32_t ret = 0;

    for (unsigned int i = 0; i < VKD3D_VEC4_SIZE; ++i)
    {
        unsigned int s = vsir_swizzle_get_component(second, i);
        vsir_swizzle_set_component(&ret, i, vsir_swizzle_get_component(first, s));
    }
    return ret;
}

void vsir_operand_init(struct vsir_operand *reg, enum vsir_register_type reg_type,
        enum vsir_data_type data_type, unsigned int idx_count)
{
    reg->type = reg_type;
    reg->precision = VKD3D_SHADER_REGISTER_PRECISION_DEFAULT;
    reg->non_uniform = false;
    reg->data_type = data_type;
    reg->idx[0].offset = ~0u;
    reg->idx[0].rel_addr = NULL;
    reg->idx[0].is_in_bounds = false;
    reg->idx[1].offset = ~0u;
    reg->idx[1].rel_addr = NULL;
    reg->idx[1].is_in_bounds = false;
    reg->idx[2].offset = ~0u;
    reg->idx[2].rel_addr = NULL;
    reg->idx[2].is_in_bounds = false;
    reg->idx_count = idx_count;
    reg->dimension = VSIR_DIMENSION_SCALAR;
    reg->alignment = 0;
}

static bool vsir_operand_is_phase_instance_id(const struct vsir_operand *operand)
{
    return operand->type == VSIR_REGISTER_FORKINSTID || operand->type == VSIR_REGISTER_JOININSTID;
}

void vsir_src_operand_init(struct vsir_src_operand *src, enum vsir_register_type reg_type,
        enum vsir_data_type data_type, unsigned int idx_count)
{
    vsir_operand_init(&src->reg, reg_type, data_type, idx_count);
    src->swizzle = 0;
    src->modifiers = VKD3DSPSM_NONE;
    src->owner_index = 0;
}

static void vsir_src_operand_init_const_f32(struct vsir_src_operand *src, float value)
{
    vsir_src_operand_init(src, VSIR_REGISTER_IMMCONST, VSIR_DATA_F32, 0);
    src->reg.u.immconst_f32[0] = value;
}

static void vsir_src_operand_init_const_i32(struct vsir_src_operand *src, int32_t value)
{
    vsir_src_operand_init(src, VSIR_REGISTER_IMMCONST, VSIR_DATA_I32, 0);
    src->reg.u.immconst_u32[0] = value;
}

static void vsir_src_operand_init_const_u32(struct vsir_src_operand *src, uint32_t value)
{
    vsir_src_operand_init(src, VSIR_REGISTER_IMMCONST, VSIR_DATA_U32, 0);
    src->reg.u.immconst_u32[0] = value;
}

static void vsir_src_operand_init_io(struct vsir_src_operand *src, enum vsir_register_type reg_type,
        const struct vsir_signature_element *e, unsigned int idx_count)
{
    vsir_src_operand_init(src, reg_type, vsir_data_type_from_component_type(e->component_type), idx_count);
    src->reg.dimension = VSIR_DIMENSION_VEC4;
    src->swizzle = vsir_swizzle_from_writemask(e->mask);
}

void vsir_src_operand_init_label(struct vsir_src_operand *src, unsigned int label_id)
{
    vsir_src_operand_init(src, VSIR_REGISTER_LABEL, VSIR_DATA_UNUSED, 1);
    src->reg.dimension = VSIR_DIMENSION_NONE;
    src->reg.idx[0].offset = label_id;
}

static void vsir_src_operand_init_parameter(struct vsir_src_operand *src, uint32_t idx, enum vsir_data_type type)
{
    vsir_src_operand_init(src, VSIR_REGISTER_PARAMETER, type, 1);
    src->reg.idx[0].offset = idx;
}

static void vsir_src_operand_init_parameter_vec4(struct vsir_src_operand *src, uint32_t idx, enum vsir_data_type type)
{
    vsir_src_operand_init(src, VSIR_REGISTER_PARAMETER, type, 1);
    src->reg.idx[0].offset = idx;
    src->reg.dimension = VSIR_DIMENSION_VEC4;
    src->swizzle = VKD3D_SHADER_NO_SWIZZLE;
}

static void vsir_src_operand_init_resource(struct vsir_src_operand *src, unsigned int id, unsigned int idx)
{
    vsir_src_operand_init(src, VSIR_REGISTER_RESOURCE, VSIR_DATA_UNUSED, 2);
    src->reg.idx[0].offset = id;
    src->reg.idx[1].offset = idx;
    src->reg.dimension = VSIR_DIMENSION_VEC4;
    src->swizzle = VKD3D_SHADER_NO_SWIZZLE;
}

static void vsir_src_operand_init_sampler(struct vsir_src_operand *src, unsigned int id, unsigned int idx)
{
    vsir_src_operand_init(src, VSIR_REGISTER_SAMPLER, VSIR_DATA_UNUSED, 2);
    src->reg.idx[0].offset = id;
    src->reg.idx[1].offset = idx;
    src->reg.dimension = VSIR_DIMENSION_NONE;
}

static void vsir_src_operand_init_ssa(struct vsir_src_operand *src, unsigned int idx,
        enum vsir_data_type data_type, enum vsir_dimension dimension)
{
    vsir_src_operand_init(src, VSIR_REGISTER_SSA, data_type, 1);
    src->reg.idx[0].offset = idx;

    if (dimension == VSIR_DIMENSION_VEC4)
    {
        src->reg.dimension = VSIR_DIMENSION_VEC4;
        src->swizzle = VKD3D_SHADER_NO_SWIZZLE;
    }
}

static void vsir_src_operand_init_ssa_scalar(struct vsir_src_operand *src,
        unsigned int idx, enum vsir_data_type data_type)
{
    vsir_src_operand_init_ssa(src, idx, data_type, VSIR_DIMENSION_SCALAR);
}

static void vsir_src_operand_init_ssa_bool(struct vsir_src_operand *src, unsigned int idx)
{
    vsir_src_operand_init_ssa_scalar(src, idx, VSIR_DATA_BOOL);
}

static void vsir_src_operand_init_ssa_f32(struct vsir_src_operand *src, unsigned int idx)
{
    vsir_src_operand_init_ssa_scalar(src, idx, VSIR_DATA_F32);
}

void vsir_src_operand_init_ssa_f32v4(struct vsir_src_operand *src, unsigned int idx)
{
    vsir_src_operand_init_ssa(src, idx, VSIR_DATA_F32, VSIR_DIMENSION_VEC4);
}

static void vsir_src_operand_init_temp_bool(struct vsir_src_operand *src, unsigned int idx)
{
    vsir_src_operand_init(src, VSIR_REGISTER_TEMP, VSIR_DATA_BOOL, 1);
    src->reg.idx[0].offset = idx;
}

static void vsir_src_operand_init_temp_f32(struct vsir_src_operand *src, unsigned int idx)
{
    vsir_src_operand_init(src, VSIR_REGISTER_TEMP, VSIR_DATA_F32, 1);
    src->reg.idx[0].offset = idx;
}

static void vsir_src_operand_init_temp_f32v4(struct vsir_src_operand *src, unsigned int idx)
{
    vsir_src_operand_init(src, VSIR_REGISTER_TEMP, VSIR_DATA_F32, 1);
    src->reg.dimension = VSIR_DIMENSION_VEC4;
    src->swizzle = VKD3D_SHADER_NO_SWIZZLE;
    src->reg.idx[0].offset = idx;
}

static void vsir_src_operand_init_temp_u32(struct vsir_src_operand *src, unsigned int idx)
{
    vsir_src_operand_init(src, VSIR_REGISTER_TEMP, VSIR_DATA_U32, 1);
    src->reg.idx[0].offset = idx;
}

void vsir_dst_operand_init(struct vsir_dst_operand *dst, enum vsir_register_type reg_type,
        enum vsir_data_type data_type, unsigned int idx_count)
{
    vsir_operand_init(&dst->reg, reg_type, data_type, idx_count);
    dst->write_mask = VKD3DSP_WRITEMASK_0;
    dst->modifiers = VKD3DSPDM_NONE;
    dst->shift = 0;
}

static void vsir_dst_operand_init_io(struct vsir_dst_operand *dst, enum vsir_register_type reg_type,
        const struct vsir_signature_element *e, unsigned int idx_count)
{
    vsir_dst_operand_init(dst, reg_type, vsir_data_type_from_component_type(e->component_type), idx_count);
    dst->reg.dimension = VSIR_DIMENSION_VEC4;
    dst->write_mask = e->mask;
}

void vsir_dst_operand_init_null(struct vsir_dst_operand *dst)
{
    vsir_dst_operand_init(dst, VSIR_REGISTER_NULL, VSIR_DATA_UNUSED, 0);
    dst->reg.dimension = VSIR_DIMENSION_NONE;
    dst->write_mask = 0;
}

static void vsir_dst_operand_init_ssa(struct vsir_dst_operand *dst, unsigned int idx,
        enum vsir_data_type data_type, enum vsir_dimension dimension)
{
    vsir_dst_operand_init(dst, VSIR_REGISTER_SSA, data_type, 1);
    dst->reg.idx[0].offset = idx;

    if (dimension == VSIR_DIMENSION_VEC4)
    {
        dst->reg.dimension = VSIR_DIMENSION_VEC4;
        dst->write_mask = VKD3DSP_WRITEMASK_ALL;
    }
}

static void vsir_dst_operand_init_ssa_scalar(struct vsir_dst_operand *dst,
        unsigned int idx, enum vsir_data_type data_type)
{
    vsir_dst_operand_init_ssa(dst, idx, data_type, VSIR_DIMENSION_SCALAR);
}

static void vsir_dst_operand_init_ssa_bool(struct vsir_dst_operand *dst, unsigned int idx)
{
    vsir_dst_operand_init_ssa_scalar(dst, idx, VSIR_DATA_BOOL);
}

static void vsir_dst_operand_init_ssa_f32(struct vsir_dst_operand *dst, unsigned int idx)
{
    vsir_dst_operand_init_ssa_scalar(dst, idx, VSIR_DATA_F32);
}

void vsir_dst_operand_init_ssa_f32v4(struct vsir_dst_operand *dst, unsigned int idx)
{
    vsir_dst_operand_init_ssa(dst, idx, VSIR_DATA_F32, VSIR_DIMENSION_VEC4);
}

static void vsir_dst_operand_init_temp_bool(struct vsir_dst_operand *dst, unsigned int idx)
{
    vsir_dst_operand_init(dst, VSIR_REGISTER_TEMP, VSIR_DATA_BOOL, 1);
    dst->reg.idx[0].offset = idx;
}

static void vsir_dst_operand_init_temp_f32v4(struct vsir_dst_operand *dst, unsigned int idx)
{
    vsir_dst_operand_init(dst, VSIR_REGISTER_TEMP, VSIR_DATA_F32, 1);
    dst->reg.idx[0].offset = idx;
    dst->reg.dimension = VSIR_DIMENSION_VEC4;
}

static void vsir_dst_operand_init_temp_u32(struct vsir_dst_operand *dst, unsigned int idx)
{
    vsir_dst_operand_init(dst, VSIR_REGISTER_TEMP, VSIR_DATA_U32, 1);
    dst->reg.idx[0].offset = idx;
}

static void vsir_dst_operand_init_output(struct vsir_dst_operand *dst,
        enum vsir_data_type data_type, uint32_t idx, uint32_t write_mask)
{
    vsir_dst_operand_init(dst, VSIR_REGISTER_OUTPUT, data_type, 1);
    dst->reg.idx[0].offset = idx;
    dst->reg.dimension = VSIR_DIMENSION_VEC4;
    dst->write_mask = write_mask;
}

void vsir_instruction_init(struct vkd3d_shader_instruction *ins,
        const struct vkd3d_shader_location *location, enum vkd3d_shader_opcode opcode)
{
    *ins = (struct vkd3d_shader_instruction)
    {
        .location = *location,
        .opcode = opcode,
        .resource_data_type = {VSIR_DATA_F32, VSIR_DATA_F32, VSIR_DATA_F32, VSIR_DATA_F32},
    };
}

bool vsir_instruction_init_with_params(struct vsir_program *program,
        struct vkd3d_shader_instruction *ins, const struct vkd3d_shader_location *location,
        enum vkd3d_shader_opcode opcode, unsigned int dst_count, unsigned int src_count)
{
    vsir_instruction_init(ins, location, opcode);
    ins->dst_count = dst_count;
    ins->src_count = src_count;

    if (!(ins->dst = vsir_program_get_dst_operands(program, ins->dst_count)))
    {
        ERR("Failed to allocate %u destination parameters.\n", dst_count);
        return false;
    }

    if (!(ins->src = vsir_program_get_src_operands(program, ins->src_count)))
    {
        ERR("Failed to allocate %u source parameters.\n", src_count);
        return false;
    }

    memset(ins->dst, 0, sizeof(*ins->dst) * ins->dst_count);
    memset(ins->src, 0, sizeof(*ins->src) * ins->src_count);
    return true;
}

static bool vsir_instruction_init_label(struct vkd3d_shader_instruction *ins,
        const struct vkd3d_shader_location *location, unsigned int label_id, struct vsir_program *program)
{
    struct vsir_src_operand *src;

    if (!(src = vsir_program_get_src_operands(program, 1)))
        return false;

    vsir_src_operand_init_label(src, label_id);

    vsir_instruction_init(ins, location, VSIR_OP_LABEL);
    ins->src = src;
    ins->src_count = 1;

    return true;
}

static bool vsir_instruction_is_dcl(const struct vkd3d_shader_instruction *instruction)
{
    enum vkd3d_shader_opcode opcode = instruction->opcode;
    return (VSIR_OP_DCL <= opcode && opcode <= VSIR_OP_DCL_VERTICES_OUT)
            || opcode == VSIR_OP_HS_DECLS || opcode == VSIR_OP_DEF
            || opcode == VSIR_OP_DEFI || opcode == VSIR_OP_DEFB;
}

/* NOTE: Immediate constant buffers are not cloned, so the source must not be destroyed while the
 * destination is in use. This seems like a reasonable requirement given how this is currently used. */
static bool vsir_program_iterator_clone_instruction(struct vsir_program *program,
        struct vsir_program_iterator *dst_it, const struct vkd3d_shader_instruction *src)
{
    struct vkd3d_shader_instruction *dst = vsir_program_iterator_current(dst_it);

    *dst = *src;

    if (dst->dst_count && !(dst->dst = vsir_program_clone_dst_operands(program, dst->dst, dst->dst_count)))
        return false;

    return !dst->src_count || (dst->src = vsir_program_clone_src_operands(program, dst->src, dst->src_count));
}

static bool get_opcode_from_rel_op(enum vkd3d_shader_rel_op rel_op,
        enum vsir_data_type data_type, enum vkd3d_shader_opcode *opcode, bool *requires_swap)
{
    switch (rel_op)
    {
        case VKD3D_SHADER_REL_OP_LT:
        case VKD3D_SHADER_REL_OP_GT:
            *requires_swap = (rel_op == VKD3D_SHADER_REL_OP_GT);
            if (data_type == VSIR_DATA_F32)
            {
                *opcode = VSIR_OP_LTO;
                return true;
            }
            break;

        case VKD3D_SHADER_REL_OP_GE:
        case VKD3D_SHADER_REL_OP_LE:
            *requires_swap = (rel_op == VKD3D_SHADER_REL_OP_LE);
            if (data_type == VSIR_DATA_F32)
            {
                *opcode = VSIR_OP_GEO;
                return true;
            }
            break;

        case VKD3D_SHADER_REL_OP_EQ:
            *requires_swap = false;
            if (data_type == VSIR_DATA_F32)
            {
                *opcode = VSIR_OP_EQO;
                return true;
            }
            break;

        case VKD3D_SHADER_REL_OP_NE:
            *requires_swap = false;
            if (data_type == VSIR_DATA_F32)
            {
                *opcode = VSIR_OP_NEO;
                return true;
            }
            break;
    }
    return false;
}

static enum vkd3d_result vsir_program_normalize_addr(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct vkd3d_shader_instruction *ins, *ins2;
    unsigned int tmp_idx = ~0u;
    unsigned int k, r;

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        if (ins->opcode == VSIR_OP_MOV && ins->dst[0].reg.type == VSIR_REGISTER_ADDR)
        {
            if (tmp_idx == ~0u)
                tmp_idx = program->temp_count++;

            ins->opcode = VSIR_OP_FTOU;
            vsir_operand_init(&ins->dst[0].reg, VSIR_REGISTER_TEMP, VSIR_DATA_U32, 1);
            ins->dst[0].reg.idx[0].offset = tmp_idx;
            ins->dst[0].reg.dimension = VSIR_DIMENSION_VEC4;
        }
        else if (ins->opcode == VSIR_OP_MOVA)
        {
            if (tmp_idx == ~0u)
                tmp_idx = program->temp_count++;

            if (!vsir_program_iterator_insert_after(&it, 1))
                return VKD3D_ERROR_OUT_OF_MEMORY;
            ins = vsir_program_iterator_current(&it);

            ins->opcode = VSIR_OP_ROUND_NE;
            vsir_operand_init(&ins->dst[0].reg, VSIR_REGISTER_TEMP, VSIR_DATA_F32, 1);
            ins->dst[0].reg.idx[0].offset = tmp_idx;
            ins->dst[0].reg.dimension = VSIR_DIMENSION_VEC4;

            ins2 = vsir_program_iterator_next(&it);
            if (!vsir_instruction_init_with_params(program, ins2, &ins->location, VSIR_OP_FTOU, 1, 1))
                return VKD3D_ERROR_OUT_OF_MEMORY;

            vsir_operand_init(&ins2->dst[0].reg, VSIR_REGISTER_TEMP, VSIR_DATA_U32, 1);
            ins2->dst[0].reg.idx[0].offset = tmp_idx;
            ins2->dst[0].reg.dimension = VSIR_DIMENSION_VEC4;
            ins2->dst[0].write_mask = ins->dst[0].write_mask;
            ins->dst[0].write_mask = VKD3DSP_WRITEMASK_ALL;

            vsir_operand_init(&ins2->src[0].reg, VSIR_REGISTER_TEMP, VSIR_DATA_F32, 1);
            ins2->src[0].reg.idx[0].offset = tmp_idx;
            ins2->src[0].reg.dimension = VSIR_DIMENSION_VEC4;
            ins2->src[0].swizzle = VKD3D_SHADER_NO_SWIZZLE;
        }

        for (k = 0; k < ins->src_count; ++k)
        {
            struct vsir_src_operand *src = &ins->src[k];

            for (r = 0; r < src->reg.idx_count; ++r)
            {
                struct vsir_src_operand *rel = src->reg.idx[r].rel_addr;

                if (rel && rel->reg.type == VSIR_REGISTER_ADDR)
                {
                    if (tmp_idx == ~0u)
                        tmp_idx = program->temp_count++;

                    vsir_operand_init(&rel->reg, VSIR_REGISTER_TEMP, VSIR_DATA_U32, 1);
                    rel->reg.idx[0].offset = tmp_idx;
                    rel->reg.dimension = VSIR_DIMENSION_VEC4;
                }
            }
        }
    }

    return VKD3D_OK;
}

static enum vkd3d_result vsir_program_lower_breakc(struct vsir_program *program,
        struct vsir_program_iterator *brk, struct vkd3d_shader_message_context *message_context)
{
    struct vkd3d_shader_instruction *ins = vsir_program_iterator_current(brk);
    const struct vkd3d_shader_location location = ins->location;
    const struct vsir_src_operand *src = ins->src;
    struct vsir_program_iterator it;
    enum vkd3d_shader_opcode opcode;
    unsigned int cmp_id;
    bool swap;

    /* break_cmp SRC0, SRC1
     *      ->
     * <CMP> srCMP, SRC0, SRC1
     * breakp_nz srCMP */

    if (!(get_opcode_from_rel_op(ins->flags, src[0].reg.data_type, &opcode, &swap)))
    {
        vkd3d_shader_error(message_context, &location, VKD3D_SHADER_ERROR_VSIR_NOT_IMPLEMENTED,
                "Unhandled comparison operation %#x for data type \"%s\" (%#x).", ins->flags,
                vsir_data_type_get_name(src[0].reg.data_type, "<unknown>"), src[0].reg.data_type);
        return VKD3D_ERROR_NOT_IMPLEMENTED;
    }

    if (!(ins = vsir_program_iterator_insert_before(brk, &it, 1)))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    if (!vsir_instruction_init_with_params(program, ins, &location, opcode, 1, 2))
        goto fail;
    cmp_id = program->ssa_count++;
    vsir_dst_operand_init_ssa(&ins->dst[0], cmp_id, VSIR_DATA_U32, VSIR_DIMENSION_SCALAR);
    ins->src[0] = src[swap];
    ins->src[1] = src[!swap];

    ins = vsir_program_iterator_next(&it);
    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_BREAKP, 0, 1))
        goto fail;
    ins->flags = VKD3D_SHADER_CONDITIONAL_OP_NZ;
    vsir_src_operand_init_ssa(&ins->src[0], cmp_id, VSIR_DATA_U32, VSIR_DIMENSION_SCALAR);

    return VKD3D_OK;

fail:
    vsir_program_iterator_nop_range(&it, brk, &location);

    return VKD3D_ERROR_OUT_OF_MEMORY;
}

static enum vkd3d_result vsir_program_lower_dp2add(struct vsir_program *program, struct vsir_program_iterator *dp2add)
{
    struct vkd3d_shader_instruction *ins = vsir_program_iterator_current(dp2add);
    const struct vkd3d_shader_location location = ins->location;
    const struct vsir_src_operand *src = ins->src;
    const struct vsir_dst_operand *dst = ins->dst;
    struct vsir_program_iterator it;
    unsigned int dot_id;

    /* dp2add DST, SRC0, SRC1, SRC2
     *      ->
     * dp2 srDOT, SRC0, SRC1
     * add DST, srDOT, SRC2 */

    if (!(ins = vsir_program_iterator_insert_before(dp2add, &it, 1)))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_DP2, 1, 2))
        goto fail;
    dot_id = program->ssa_count++;
    vsir_dst_operand_init_ssa(&ins->dst[0], dot_id, src[0].reg.data_type, VSIR_DIMENSION_SCALAR);
    ins->src[0] = src[0];
    ins->src[1] = src[1];

    ins = vsir_program_iterator_next(&it);
    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_ADD, 1, 2))
        goto fail;
    ins->dst[0] = dst[0];
    vsir_src_operand_init_ssa(&ins->src[0], dot_id, src[0].reg.data_type, VSIR_DIMENSION_SCALAR);
    ins->src[1] = src[2];

    return VKD3D_OK;

fail:
    vsir_program_iterator_nop_range(&it, dp2add, &location);

    return VKD3D_ERROR_OUT_OF_MEMORY;
}

static enum vkd3d_result vsir_program_lower_ifc(struct vsir_program *program,
        struct vsir_program_iterator *it, unsigned int *tmp_idx,
        struct vkd3d_shader_message_context *message_context)
{
    struct vkd3d_shader_instruction *ifc, *ins;
    enum vkd3d_shader_opcode opcode;
    bool swap;

    if (!vsir_program_iterator_insert_after(it, 2))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    ifc = vsir_program_iterator_current(it);

    if (*tmp_idx == ~0u)
        *tmp_idx = program->temp_count++;

    /* Replace ifc comparison with actual comparison, saving the result in the tmp register. */
    if (!(get_opcode_from_rel_op(ifc->flags, ifc->src[0].reg.data_type, &opcode, &swap)))
    {
        vkd3d_shader_error(message_context, &ifc->location, VKD3D_SHADER_ERROR_VSIR_NOT_IMPLEMENTED,
                "Aborting due to not yet implemented feature: opcode for rel_op %u and data type %u.",
                ifc->flags, ifc->src[0].reg.data_type);
        return VKD3D_ERROR_NOT_IMPLEMENTED;
    }

    ins = vsir_program_iterator_next(it);
    if (!vsir_instruction_init_with_params(program, ins, &ifc->location, opcode, 1, 2))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    vsir_operand_init(&ins->dst[0].reg, VSIR_REGISTER_TEMP, VSIR_DATA_U32, 1);
    ins->dst[0].reg.dimension = VSIR_DIMENSION_VEC4;
    ins->dst[0].reg.idx[0].offset = *tmp_idx;
    ins->dst[0].write_mask = VKD3DSP_WRITEMASK_0;

    ins->src[0] = ifc->src[swap];
    ins->src[1] = ifc->src[!swap];

    /* Create new if instruction using the previous result. */
    ins = vsir_program_iterator_next(it);
    if (!vsir_instruction_init_with_params(program, ins, &ifc->location, VSIR_OP_IF, 0, 1))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    ins->flags = VKD3D_SHADER_CONDITIONAL_OP_NZ;

    vsir_operand_init(&ins->src[0].reg, VSIR_REGISTER_TEMP, VSIR_DATA_U32, 1);
    ins->src[0].reg.dimension = VSIR_DIMENSION_VEC4;
    ins->src[0].reg.idx[0].offset = *tmp_idx;
    ins->src[0].swizzle = VKD3D_SHADER_SWIZZLE(X, X, X, X);

    /* Make the original instruction no-op */
    vkd3d_shader_instruction_make_nop(ifc);

    return VKD3D_OK;
}

static enum vkd3d_result vsir_program_lower_lrp(struct vsir_program *program, struct vsir_program_iterator *lrp)
{
    struct vkd3d_shader_instruction *ins = vsir_program_iterator_current(lrp);
    const struct vkd3d_shader_location location = ins->location;
    const struct vsir_src_operand *src = ins->src;
    const struct vsir_dst_operand *dst = ins->dst;
    struct vsir_program_iterator it;
    unsigned int neg_id, mad_id;

    /* lrp DST, SRC0, SRC1, SRC2
     *      ->
     * neg srNEG, SRC0
     * mad srMAD, srNEG, SRC2, SRC2
     * mad DST, SRC0, SRC1, srMAD */

    if (!(ins = vsir_program_iterator_insert_before(lrp, &it, 2)))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_NEG, 1, 1))
        goto fail;
    neg_id = program->ssa_count++;
    vsir_dst_operand_init_ssa(&ins->dst[0], neg_id, src[0].reg.data_type, src[0].reg.dimension);
    ins->src[0] = src[0];

    ins = vsir_program_iterator_next(&it);
    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_MAD, 1, 3))
        goto fail;
    mad_id = program->ssa_count++;
    vsir_dst_operand_init_ssa(&ins->dst[0], mad_id, src[2].reg.data_type, src[2].reg.dimension);
    vsir_src_operand_init_ssa(&ins->src[0], neg_id, src[0].reg.data_type, src[0].reg.dimension);
    ins->src[1] = src[2];
    ins->src[2] = src[2];

    ins = vsir_program_iterator_next(&it);
    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_MAD, 1, 3))
        goto fail;
    ins->dst[0] = dst[0];
    ins->src[0] = src[0];
    ins->src[1] = src[1];
    vsir_src_operand_init_ssa(&ins->src[2], mad_id, src[2].reg.data_type, src[2].reg.dimension);
    /* Copy rel_addrs in second use of SRC0, to avoid multiple owners. */
    if (!vsir_operand_clone_indirect_indices(&ins->src[0].reg, program))
        goto fail;

    return VKD3D_OK;

fail:
    vsir_program_iterator_nop_range(&it, lrp, &location);

    return VKD3D_ERROR_OUT_OF_MEMORY;
}

static enum vkd3d_result vsir_program_lower_mnxn(struct vsir_program *program, struct vsir_program_iterator *mnxn)
{
    struct vkd3d_shader_instruction *ins = vsir_program_iterator_current(mnxn);
    const struct vkd3d_shader_location location = ins->location;
    const struct vsir_src_operand *src = ins->src;
    const struct vsir_dst_operand *dst = ins->dst;
    struct vsir_program_iterator it;
    enum vkd3d_shader_opcode opcode;
    unsigned int reg_count;

    /* mNxM DST, SRC0, SRC1
     *      ->
     * dpN DST.x, SRC0, SRC1
     * ...
     * dpN DST.(M-1), SRC0, SRC1+(M-1) */

    switch (ins->opcode)
    {
        case VSIR_OP_M3x2:
            reg_count = 2;
            opcode = VSIR_OP_DP3;
            break;
        case VSIR_OP_M3x3:
            reg_count = 3;
            opcode = VSIR_OP_DP3;
            break;
        case VSIR_OP_M3x4:
            reg_count = 4;
            opcode = VSIR_OP_DP3;
            break;
        case VSIR_OP_M4x3:
            reg_count = 3;
            opcode = VSIR_OP_DP4;
            break;
        case VSIR_OP_M4x4:
            reg_count = 4;
            opcode = VSIR_OP_DP4;
            break;
        default:
            vkd3d_unreachable();
    }

    VKD3D_ASSERT(dst[0].write_mask == ((1u << reg_count) - 1));
    VKD3D_ASSERT(src[1].reg.idx_count == 1);

    if (!(ins = vsir_program_iterator_insert_before(mnxn, &it, reg_count - 1)))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    for (unsigned int i = 0; i < reg_count; ++i)
    {
        if (!vsir_instruction_init_with_params(program, ins, &location, opcode, 1, 2))
            goto fail;
        ins->dst[0] = dst[0];
        ins->dst[0].write_mask = (VKD3DSP_WRITEMASK_0 << i);

        ins->src[0] = src[0];
        ins->src[1] = src[1];
        ins->src[1].reg.idx[0].offset += i;

        /* Copy rel_addrs to avoid multiple owners. */
        if (!vsir_operand_clone_indirect_indices(&ins->dst[0].reg, program))
            goto fail;
        if (!vsir_operand_clone_indirect_indices(&ins->src[0].reg, program))
            goto fail;
        if (!vsir_operand_clone_indirect_indices(&ins->src[1].reg, program))
            goto fail;

        ins = vsir_program_iterator_next(&it);
    }

    return VKD3D_OK;

fail:
    vsir_program_iterator_nop_range(&it, mnxn, &location);

    return VKD3D_ERROR_OUT_OF_MEMORY;
}

static enum vkd3d_result vsir_program_lower_nrm(struct vsir_program *program, struct vsir_program_iterator *nrm)
{
    struct vkd3d_shader_instruction *ins = vsir_program_iterator_current(nrm);
    const struct vkd3d_shader_location location = ins->location;
    const struct vsir_src_operand *src = ins->src;
    const struct vsir_dst_operand *dst = ins->dst;
    unsigned int dot_id, rsq_id, mul_id;
    struct vsir_program_iterator it;

    /* nrm DST, SRC
     *      ->
     * dp3 srDOT, SRC, SRC
     * rsq srRSQ, srDOT
     * mul srMUL, srRSQ, SRC
     * movc DST, srDOT, srMUL, srDOT */

    if (!(ins = vsir_program_iterator_insert_before(nrm, &it, 3)))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_DP3, 1, 2))
        goto fail;
    dot_id = program->ssa_count++;
    vsir_dst_operand_init_ssa(&ins->dst[0], dot_id, src[0].reg.data_type, VSIR_DIMENSION_SCALAR);
    ins->src[0] = src[0];
    ins->src[1] = src[0];

    ins = vsir_program_iterator_next(&it);
    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_RSQ, 1, 1))
        goto fail;
    rsq_id = program->ssa_count++;
    vsir_dst_operand_init_ssa(&ins->dst[0], rsq_id, src[0].reg.data_type, VSIR_DIMENSION_SCALAR);
    vsir_src_operand_init_ssa(&ins->src[0], dot_id, src[0].reg.data_type, VSIR_DIMENSION_SCALAR);

    ins = vsir_program_iterator_next(&it);
    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_MUL, 1, 2))
        goto fail;
    mul_id = program->ssa_count++;
    vsir_dst_operand_init_ssa(&ins->dst[0], mul_id, src[0].reg.data_type, dst[0].reg.dimension);
    vsir_src_operand_init_ssa(&ins->src[0], rsq_id, src[0].reg.data_type, VSIR_DIMENSION_SCALAR);
    ins->src[1] = src[0];

    ins = vsir_program_iterator_next(&it);
    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_MOVC, 1, 3))
        goto fail;
    ins->dst[0] = dst[0];
    vsir_src_operand_init_ssa(&ins->src[0], dot_id, VSIR_DATA_U32, VSIR_DIMENSION_SCALAR);
    vsir_src_operand_init_ssa(&ins->src[1], mul_id, src[0].reg.data_type, dst[0].reg.dimension);
    vsir_src_operand_init_ssa(&ins->src[2], dot_id, src[0].reg.data_type, VSIR_DIMENSION_SCALAR);

    return VKD3D_OK;

fail:
    vsir_program_iterator_nop_range(&it, nrm, &location);

    return VKD3D_ERROR_OUT_OF_MEMORY;
}

static enum vkd3d_result vsir_program_lower_pow(struct vsir_program *program, struct vsir_program_iterator *pow)
{
    struct vkd3d_shader_instruction *ins = vsir_program_iterator_current(pow);
    const struct vkd3d_shader_location location = ins->location;
    unsigned int abs_id, log_id, ne_id, movc_id, mul_id;
    const struct vsir_src_operand *src = ins->src;
    const struct vsir_dst_operand *dst = ins->dst;
    struct vsir_program_iterator it;

    /* pow DST, SRC0, SRC1
     *      ->
     * abs srABS, SRC0.x
     * log srLOG, srABS
     * ne srNE, SRC1.x, l(0.0f)
     * movc srMOVC, srNE, srLOG, srABS
     * mul srMUL, srMOVC, SRC1.x
     * exp DST, srMUL */

    if (!(ins = vsir_program_iterator_insert_before(pow, &it, 5)))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_ABS, 1, 1))
        goto fail;
    abs_id = program->ssa_count++;
    vsir_dst_operand_init_ssa(&ins->dst[0], abs_id, src[0].reg.data_type, VSIR_DIMENSION_SCALAR);
    ins->src[0] = src[0];

    ins = vsir_program_iterator_next(&it);
    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_LOG, 1, 1))
        goto fail;
    log_id = program->ssa_count++;
    vsir_dst_operand_init_ssa(&ins->dst[0], log_id, src[0].reg.data_type, VSIR_DIMENSION_SCALAR);
    vsir_src_operand_init_ssa(&ins->src[0], abs_id, src[0].reg.data_type, VSIR_DIMENSION_SCALAR);

    ins = vsir_program_iterator_next(&it);
    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_NEU, 1, 2))
        goto fail;
    ne_id = program->ssa_count++;
    vsir_dst_operand_init_ssa(&ins->dst[0], ne_id, VSIR_DATA_U32, VSIR_DIMENSION_SCALAR);
    ins->src[0] = src[1];
    vsir_src_operand_init_const_f32(&ins->src[1], 0.0f);

    ins = vsir_program_iterator_next(&it);
    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_MOVC, 1, 3))
        goto fail;
    movc_id = program->ssa_count++;
    vsir_dst_operand_init_ssa(&ins->dst[0], movc_id, src[0].reg.data_type, VSIR_DIMENSION_SCALAR);
    vsir_src_operand_init_ssa(&ins->src[0], ne_id, VSIR_DATA_U32, VSIR_DIMENSION_SCALAR);
    vsir_src_operand_init_ssa(&ins->src[1], log_id, src[0].reg.data_type, VSIR_DIMENSION_SCALAR);
    vsir_src_operand_init_ssa(&ins->src[2], abs_id, src[0].reg.data_type, VSIR_DIMENSION_SCALAR);

    ins = vsir_program_iterator_next(&it);
    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_MUL, 1, 2))
        goto fail;
    mul_id = program->ssa_count++;
    vsir_dst_operand_init_ssa(&ins->dst[0], mul_id, src[0].reg.data_type, VSIR_DIMENSION_SCALAR);
    vsir_src_operand_init_ssa(&ins->src[0], movc_id, src[0].reg.data_type, VSIR_DIMENSION_SCALAR);
    ins->src[1] = src[1];
    /* Copy rel_addrs in second use of SRC1, to avoid multiple owners. */
    if (!vsir_operand_clone_indirect_indices(&ins->src[1].reg, program))
        goto fail;

    ins = vsir_program_iterator_next(&it);
    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_EXP, 1, 1))
        goto fail;
    ins->dst[0] = dst[0];
    vsir_src_operand_init_ssa(&ins->src[0], mul_id, src[0].reg.data_type, VSIR_DIMENSION_SCALAR);

    return VKD3D_OK;

fail:
    vsir_program_iterator_nop_range(&it, pow, &location);

    return VKD3D_ERROR_OUT_OF_MEMORY;
}

static enum vkd3d_result vsir_program_lower_sub(struct vsir_program *program, struct vsir_program_iterator *sub)
{
    struct vkd3d_shader_instruction *ins = vsir_program_iterator_current(sub);
    const struct vkd3d_shader_location location = ins->location;
    const struct vsir_src_operand *src = ins->src;
    const struct vsir_dst_operand *dst = ins->dst;
    struct vsir_program_iterator it;
    unsigned int neg_id;

    /* sub DST, SRC0, SRC1
     *      ->
     * neg srNEG, SRC1
     * add DST, SRC0, srNEG */

    if (!(ins = vsir_program_iterator_insert_before(sub, &it, 1)))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_NEG, 1, 1))
        goto fail;
    neg_id = program->ssa_count++;
    vsir_dst_operand_init_ssa(&ins->dst[0], neg_id, src[1].reg.data_type, src[1].reg.dimension);
    ins->src[0] = src[1];

    ins = vsir_program_iterator_next(&it);
    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_ADD, 1, 2))
        goto fail;
    ins->dst[0] = dst[0];
    ins->src[0] = src[0];
    vsir_src_operand_init_ssa(&ins->src[1], neg_id, src[1].reg.data_type, src[1].reg.dimension);

    return VKD3D_OK;

fail:
    vsir_program_iterator_nop_range(&it, sub, &location);

    return VKD3D_ERROR_OUT_OF_MEMORY;
}

static enum vkd3d_result vsir_program_lower_texkill(struct vsir_program *program,
        struct vsir_program_iterator *it, unsigned int *tmp_idx)
{
    const unsigned int components_read = 3 + (program->shader_version.major >= 2);
    struct vkd3d_shader_instruction *ins, *texkill;
    unsigned int j;

    if (!vsir_program_iterator_insert_after(it, components_read + 1))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    texkill = vsir_program_iterator_current(it);

    if (*tmp_idx == ~0u)
        *tmp_idx = program->temp_count++;

    /* tmp = ins->src[0] < 0  */

    ins = vsir_program_iterator_next(it);
    if (!vsir_instruction_init_with_params(program, ins, &texkill->location, VSIR_OP_LTO, 1, 2))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    vsir_operand_init(&ins->dst[0].reg, VSIR_REGISTER_TEMP, VSIR_DATA_U32, 1);
    ins->dst[0].reg.dimension = VSIR_DIMENSION_VEC4;
    ins->dst[0].reg.idx[0].offset = *tmp_idx;
    ins->dst[0].write_mask = VKD3DSP_WRITEMASK_ALL;

    ins->src[0].reg = texkill->src[0].reg;
    ins->src[0].swizzle = VKD3D_SHADER_NO_SWIZZLE;
    vsir_operand_init(&ins->src[1].reg, VSIR_REGISTER_IMMCONST, VSIR_DATA_F32, 0);
    ins->src[1].reg.dimension = VSIR_DIMENSION_VEC4;
    ins->src[1].reg.u.immconst_f32[0] = 0.0f;
    ins->src[1].reg.u.immconst_f32[1] = 0.0f;
    ins->src[1].reg.u.immconst_f32[2] = 0.0f;
    ins->src[1].reg.u.immconst_f32[3] = 0.0f;
    ins->src[1].swizzle = VKD3D_SHADER_NO_SWIZZLE;

    /* tmp.x = tmp.x || tmp.y */
    /* tmp.x = tmp.x || tmp.z */
    /* tmp.x = tmp.x || tmp.w, if sm >= 2.0 */

    for (j = 1; j < components_read; ++j)
    {
        ins = vsir_program_iterator_next(it);
        if (!(vsir_instruction_init_with_params(program, ins, &texkill->location, VSIR_OP_OR, 1, 2)))
            return VKD3D_ERROR_OUT_OF_MEMORY;

        vsir_operand_init(&ins->dst[0].reg, VSIR_REGISTER_TEMP, VSIR_DATA_U32, 1);
        ins->dst[0].reg.dimension = VSIR_DIMENSION_VEC4;
        ins->dst[0].reg.idx[0].offset = *tmp_idx;
        ins->dst[0].write_mask = VKD3DSP_WRITEMASK_0;

        vsir_operand_init(&ins->src[0].reg, VSIR_REGISTER_TEMP, VSIR_DATA_U32, 1);
        ins->src[0].reg.dimension = VSIR_DIMENSION_VEC4;
        ins->src[0].reg.idx[0].offset = *tmp_idx;
        ins->src[0].swizzle = VKD3D_SHADER_SWIZZLE(X, X, X, X);
        vsir_operand_init(&ins->src[1].reg, VSIR_REGISTER_TEMP, VSIR_DATA_U32, 1);
        ins->src[1].reg.dimension = VSIR_DIMENSION_VEC4;
        ins->src[1].reg.idx[0].offset = *tmp_idx;
        ins->src[1].swizzle = vkd3d_shader_create_swizzle(j, j, j, j);
    }

    /* discard_nz tmp.x */

    ins = vsir_program_iterator_next(it);
    if (!(vsir_instruction_init_with_params(program, ins, &texkill->location, VSIR_OP_DISCARD, 0, 1)))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    ins->flags = VKD3D_SHADER_CONDITIONAL_OP_NZ;

    vsir_operand_init(&ins->src[0].reg, VSIR_REGISTER_TEMP, VSIR_DATA_U32, 1);
    ins->src[0].reg.dimension = VSIR_DIMENSION_VEC4;
    ins->src[0].reg.idx[0].offset = *tmp_idx;
    ins->src[0].swizzle = VKD3D_SHADER_SWIZZLE(X, X, X, X);

    /* Make the original instruction no-op */
    vkd3d_shader_instruction_make_nop(texkill);

    return VKD3D_OK;
}

/* The Shader Model 5 Assembly documentation states: "If components of a mad
 * instruction are tagged as precise, the hardware must execute a mad instruction
 * or the exact equivalent, and it cannot split it into a multiply followed by an add."
 * But DXIL.rst states the opposite: "Floating point multiply & add. This operation is
 * not fused for "precise" operations."
 * Windows drivers seem to conform with the latter, for SM 4-5 and SM 6. */
static enum vkd3d_result vsir_program_lower_precise_mad(struct vsir_program *program,
        struct vsir_program_iterator *it)
{
    struct vkd3d_shader_instruction *mad, *mul_ins, *add_ins;
    struct vsir_dst_operand *mul_dst;

    mad = vsir_program_iterator_current(it);

    if (!(mad->flags & VKD3DSI_PRECISE_XYZW))
        return VKD3D_OK;

    if (!vsir_program_iterator_insert_after(it, 1))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    mul_ins = vsir_program_iterator_current(it);
    add_ins = vsir_program_iterator_next(it);

    mul_ins->opcode = VSIR_OP_MUL;
    mul_ins->src_count = 2;

    if (!(vsir_instruction_init_with_params(program, add_ins, &mul_ins->location, VSIR_OP_ADD, 1, 2)))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    add_ins->flags = mul_ins->flags & VKD3DSI_PRECISE_XYZW;

    mul_dst = mul_ins->dst;
    *add_ins->dst = *mul_dst;

    vsir_dst_operand_init_ssa(mul_dst, program->ssa_count, mul_ins->src[0].reg.data_type, VSIR_DIMENSION_VEC4);
    vsir_src_operand_init_ssa(&add_ins->src[0], program->ssa_count++,
            mul_ins->src[0].reg.data_type, VSIR_DIMENSION_VEC4);

    add_ins->src[1] = mul_ins->src[2];

    return VKD3D_OK;
}

/* MSL has a clz() function, but it returns 0 for negative integers. (I.e., it
 * handles signed integers like unsigned integers with the same bit pattern.) */
static enum vkd3d_result vsir_program_lower_signed_clz(struct vsir_program *program,
        struct vsir_program_iterator *clz, struct vsir_transformation_context *ctx)
{
    struct vkd3d_shader_instruction *ins = vsir_program_iterator_current(clz);
    const struct vkd3d_shader_location location = ins->location;
    const struct vsir_src_operand *src = ins->src;
    const struct vsir_dst_operand *dst = ins->dst;
    unsigned int not_id, ilt_id, movc_id;
    struct vsir_program_iterator it;

    /* firstbit_shi DST, SRC
     *      ->
     * not srNOT, SRC
     * ilt srILT, SRC, l(0)
     * movc srMOVC, srILT, srNOT, SRC
     * firstbit_hi DST, srMOVC */

    if (!(ins = vsir_program_iterator_insert_before(clz, &it, 3)))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_NOT, 1, 1))
        goto fail;
    not_id = program->ssa_count++;
    vsir_dst_operand_init_ssa(&ins->dst[0], not_id, src[0].reg.data_type, src[0].reg.dimension);
    ins->src[0] = src[0];

    ins = vsir_program_iterator_next(&it);
    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_ILT, 1, 2))
        goto fail;
    ilt_id = program->ssa_count++;
    vsir_dst_operand_init_ssa(&ins->dst[0], ilt_id, VSIR_DATA_U32, src[0].reg.dimension);
    ins->src[0] = src[0];
    if (!vsir_operand_clone_indirect_indices(&ins->src[0].reg, program))
        goto fail;
    vsir_src_operand_init_const_i32(&ins->src[1], 0);

    ins = vsir_program_iterator_next(&it);
    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_MOVC, 1, 3))
        goto fail;
    movc_id = program->ssa_count++;
    vsir_dst_operand_init_ssa(&ins->dst[0], movc_id, src[0].reg.data_type, src[0].reg.dimension);
    vsir_src_operand_init_ssa(&ins->src[0], ilt_id, VSIR_DATA_U32, src[0].reg.dimension);
    vsir_src_operand_init_ssa(&ins->src[1], not_id, src[0].reg.data_type, src[0].reg.dimension);
    ins->src[2] = src[0];
    if (!vsir_operand_clone_indirect_indices(&ins->src[2].reg, program))
        goto fail;

    ins = vsir_program_iterator_next(&it);
    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_FIRSTBIT_HI, 1, 1))
        goto fail;
    ins->dst[0] = dst[0];
    vsir_src_operand_init_ssa(&ins->src[0], movc_id, src[0].reg.data_type, src[0].reg.dimension);

    return VKD3D_OK;

fail:
    vsir_program_iterator_nop_range(&it, clz, &location);

    return VKD3D_ERROR_OUT_OF_MEMORY;
}

static enum vkd3d_result vsir_program_lower_clz(struct vsir_program *program,
        struct vsir_program_iterator *clz, struct vsir_transformation_context *ctx)
{
    struct vkd3d_shader_instruction *ins = vsir_program_iterator_current(clz);
    const struct vkd3d_shader_location location = ins->location;
    const struct vsir_src_operand *src = ins->src;
    const struct vsir_dst_operand *dst = ins->dst;
    unsigned int ieq_id, log2_id, xor_id;
    enum vkd3d_shader_opcode log2_op;
    struct vsir_program_iterator it;

    /* firstbit_(s)hi DST, SRC
     *      ->
     * {i,u}log2 srLOG2, SRC
     * xor srXOR, srLOG2, l(0x1f)
     * ieq srIEQ, srLOG2, l(~0u)
     * movc DST, srIEQ, srLOG2, srXOR */

    log2_op = ins->opcode == VSIR_OP_FIRSTBIT_HI ? VSIR_OP_ULOG2 : VSIR_OP_ILOG2;

    if (!(ins = vsir_program_iterator_insert_before(clz, &it, 3)))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    if (!vsir_instruction_init_with_params(program, ins, &location, log2_op, 1, 1))
        goto fail;
    log2_id = program->ssa_count++;
    vsir_dst_operand_init_ssa(&ins->dst[0], log2_id, dst[0].reg.data_type, dst[0].reg.dimension);
    ins->src[0] = src[0];

    ins = vsir_program_iterator_next(&it);
    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_XOR, 1, 2))
        goto fail;
    xor_id = program->ssa_count++;
    vsir_dst_operand_init_ssa(&ins->dst[0], xor_id, dst[0].reg.data_type, dst[0].reg.dimension);
    vsir_src_operand_init_ssa(&ins->src[0], log2_id, dst[0].reg.data_type, dst[0].reg.dimension);
    vsir_src_operand_init(&ins->src[1], VSIR_REGISTER_IMMCONST, dst[0].reg.data_type, 0);
    ins->src[1].reg.u.immconst_u32[0] = 0x1fu;

    ins = vsir_program_iterator_next(&it);
    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_IEQ, 1, 2))
        goto fail;
    ieq_id = program->ssa_count++;
    vsir_dst_operand_init_ssa(&ins->dst[0], ieq_id, VSIR_DATA_U32, dst[0].reg.dimension);
    vsir_src_operand_init_ssa(&ins->src[0], log2_id, dst[0].reg.data_type, dst[0].reg.dimension);
    vsir_src_operand_init(&ins->src[1], VSIR_REGISTER_IMMCONST, dst[0].reg.data_type, 0);
    ins->src[1].reg.u.immconst_u32[0] = ~0u;

    ins = vsir_program_iterator_next(&it);
    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_MOVC, 1, 3))
        goto fail;
    ins->dst[0] = dst[0];
    vsir_src_operand_init_ssa(&ins->src[0], ieq_id, VSIR_DATA_U32, dst[0].reg.dimension);
    vsir_src_operand_init_ssa(&ins->src[1], log2_id, dst[0].reg.data_type, dst[0].reg.dimension);
    vsir_src_operand_init_ssa(&ins->src[2], xor_id, dst[0].reg.data_type, dst[0].reg.dimension);

    return VKD3D_OK;

fail:
    vsir_program_iterator_nop_range(&it, clz, &location);

    return VKD3D_ERROR_OUT_OF_MEMORY;
}

static enum vkd3d_result vsir_program_lower_imul(struct vsir_program *program,
        struct vkd3d_shader_instruction *imul, struct vsir_transformation_context *ctx)
{
    if (imul->dst[0].reg.type != VSIR_REGISTER_NULL)
    {
        vkd3d_shader_error(ctx->message_context, &imul->location,
                VKD3D_SHADER_ERROR_VSIR_NOT_IMPLEMENTED,
                "Extended multiplication is not implemented.");
        return VKD3D_ERROR_NOT_IMPLEMENTED;
    }

    imul->dst[0] = imul->dst[1];
    imul->dst_count = 1;
    imul->opcode = VSIR_OP_IMUL_LOW;

    return VKD3D_OK;
}

static enum vkd3d_result vsir_program_lower_udiv(struct vsir_program *program,
        struct vsir_program_iterator *it, struct vsir_transformation_context *ctx)
{
    unsigned int count = 3, src0_id, src1_id, divisor_id;
    struct vkd3d_shader_instruction *udiv, *ins, *mov;

    udiv = vsir_program_iterator_current(it);

    if (udiv->dst_count != 2)
    {
        vkd3d_shader_error(ctx->message_context, &udiv->location,
                VKD3D_SHADER_ERROR_VSIR_INVALID_DEST_COUNT,
                "Internal compiler error: invalid destination count %zu for UDIV.",
                udiv->dst_count);
        return VKD3D_ERROR;
    }

    if (udiv->dst[0].reg.type != VSIR_REGISTER_NULL)
        count += 2;
    if (udiv->dst[1].reg.type != VSIR_REGISTER_NULL)
        count += 2;

    if (!vsir_program_iterator_insert_after(it, count))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    udiv = vsir_program_iterator_current(it);

    /* Save the sources in a SSA in case a destination collides with a source. */
    mov = vsir_program_iterator_next(it);
    if (!(vsir_instruction_init_with_params(program, mov, &udiv->location, VSIR_OP_MOV, 1, 1)))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    mov->src[0] = udiv->src[0];
    src0_id = program->ssa_count++;
    vsir_dst_operand_init_ssa(&mov->dst[0], src0_id, udiv->src[0].reg.data_type, udiv->src[0].reg.dimension);

    mov = vsir_program_iterator_next(it);
    if (!(vsir_instruction_init_with_params(program, mov, &udiv->location, VSIR_OP_MOV, 1, 1)))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    mov->src[0] = udiv->src[1];
    src1_id = program->ssa_count++;
    vsir_dst_operand_init_ssa(&mov->dst[0], src1_id, udiv->src[1].reg.data_type, udiv->src[1].reg.dimension);

    mov = vsir_program_iterator_next(it);
    if (!(vsir_instruction_init_with_params(program, mov, &udiv->location, VSIR_OP_MOVC, 1, 3)))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    vsir_src_operand_init_ssa(&mov->src[0], src1_id, udiv->src[1].reg.data_type, udiv->src[1].reg.dimension);
    vsir_src_operand_init_ssa(&mov->src[1], src1_id, udiv->src[1].reg.data_type, udiv->src[1].reg.dimension);
    vsir_operand_init(&mov->src[2].reg, VSIR_REGISTER_IMMCONST, VSIR_DATA_U32, 0);
    mov->src[2].reg.dimension = udiv->src[1].reg.dimension;
    mov->src[2].reg.u.immconst_u32[0] = 1;
    mov->src[2].reg.u.immconst_u32[1] = 1;
    mov->src[2].reg.u.immconst_u32[2] = 1;
    mov->src[2].reg.u.immconst_u32[3] = 1;
    if (mov->src[2].reg.dimension == VSIR_DIMENSION_VEC4)
        mov->src[2].swizzle = VKD3D_SHADER_NO_SWIZZLE;
    divisor_id = program->ssa_count++;
    vsir_dst_operand_init_ssa(&mov->dst[0], divisor_id, mov->src[1].reg.data_type, mov->src[1].reg.dimension);

    if (udiv->dst[0].reg.type != VSIR_REGISTER_NULL)
    {
        ins = vsir_program_iterator_next(it);

        if (!(vsir_instruction_init_with_params(program, ins, &udiv->location, VSIR_OP_UDIV_SIMPLE, 1, 2)))
            return VKD3D_ERROR_OUT_OF_MEMORY;

        ins->flags = udiv->flags;

        vsir_src_operand_init_ssa(&ins->src[0], src0_id, udiv->src[0].reg.data_type, udiv->src[0].reg.dimension);
        vsir_src_operand_init_ssa(&ins->src[1], divisor_id, udiv->src[1].reg.data_type, udiv->src[1].reg.dimension);
        vsir_dst_operand_init_ssa(&ins->dst[0], program->ssa_count,
                udiv->src[1].reg.data_type, udiv->src[1].reg.dimension);

        /* Like its TPF equivalent, division by zero is well-defined for
         * VSIR_OP_UDIV, and returns UINT_MAX. Division by zero is undefined
         * for VSIR_OP_UDIV_SIMPLE and VSIR_OP_UREM, so handle it here. */
        ins = vsir_program_iterator_next(it);
        if (!(vsir_instruction_init_with_params(program, ins, &udiv->location, VSIR_OP_MOVC, 1, 3)))
            return VKD3D_ERROR_OUT_OF_MEMORY;

        vsir_src_operand_init_ssa(&ins->src[0], src1_id, udiv->src[1].reg.data_type, udiv->src[1].reg.dimension);
        vsir_src_operand_init_ssa(&ins->src[1], program->ssa_count,
                udiv->src[1].reg.data_type, udiv->src[1].reg.dimension);
        vsir_operand_init(&ins->src[2].reg, VSIR_REGISTER_IMMCONST, VSIR_DATA_U32, 0);
        ins->src[2].reg.dimension = udiv->src[1].reg.dimension;
        ins->src[2].reg.u.immconst_u32[0] = UINT_MAX;
        ins->src[2].reg.u.immconst_u32[1] = UINT_MAX;
        ins->src[2].reg.u.immconst_u32[2] = UINT_MAX;
        ins->src[2].reg.u.immconst_u32[3] = UINT_MAX;
        if (ins->src[2].reg.dimension == VSIR_DIMENSION_VEC4)
            ins->src[2].swizzle = VKD3D_SHADER_NO_SWIZZLE;
        ins->dst[0] = udiv->dst[0];

        ++program->ssa_count;
    }

    if (udiv->dst[1].reg.type != VSIR_REGISTER_NULL)
    {
        ins = vsir_program_iterator_next(it);

        if (!(vsir_instruction_init_with_params(program, ins, &udiv->location, VSIR_OP_UREM, 1, 2)))
            return VKD3D_ERROR_OUT_OF_MEMORY;

        ins->flags = udiv->flags;

        vsir_src_operand_init_ssa(&ins->src[0], src0_id, udiv->src[0].reg.data_type, udiv->src[0].reg.dimension);
        vsir_src_operand_init_ssa(&ins->src[1], divisor_id, udiv->src[1].reg.data_type, udiv->src[1].reg.dimension);
        vsir_dst_operand_init_ssa(&ins->dst[0], program->ssa_count,
                udiv->src[1].reg.data_type, udiv->src[1].reg.dimension);

        ins = vsir_program_iterator_next(it);
        if (!(vsir_instruction_init_with_params(program, ins, &udiv->location, VSIR_OP_MOVC, 1, 3)))
            return VKD3D_ERROR_OUT_OF_MEMORY;

        vsir_src_operand_init_ssa(&ins->src[0], src1_id, udiv->src[1].reg.data_type, udiv->src[1].reg.dimension);
        vsir_src_operand_init_ssa(&ins->src[1], program->ssa_count,
                udiv->src[1].reg.data_type, udiv->src[1].reg.dimension);
        vsir_operand_init(&ins->src[2].reg, VSIR_REGISTER_IMMCONST, VSIR_DATA_U32, 0);
        ins->src[2].reg.dimension = udiv->src[1].reg.dimension;
        ins->src[2].reg.u.immconst_u32[0] = UINT_MAX;
        ins->src[2].reg.u.immconst_u32[1] = UINT_MAX;
        ins->src[2].reg.u.immconst_u32[2] = UINT_MAX;
        ins->src[2].reg.u.immconst_u32[3] = UINT_MAX;
        if (ins->src[2].reg.dimension == VSIR_DIMENSION_VEC4)
            ins->src[2].swizzle = VKD3D_SHADER_NO_SWIZZLE;
        ins->dst[0] = udiv->dst[1];

        ++program->ssa_count;
    }

    vkd3d_shader_instruction_make_nop(udiv);

    return VKD3D_OK;
}

static enum vkd3d_result vsir_program_lower_sm1_sincos(struct vsir_program *program,
        struct vsir_program_iterator *it)
{
    struct vkd3d_shader_instruction *ins, *mov, *sincos;
    unsigned int s, count;

    sincos = vsir_program_iterator_current(it);
    count = 1 + vkd3d_popcount(sincos->dst[0].write_mask & (VKD3DSP_WRITEMASK_0 | VKD3DSP_WRITEMASK_1));

    if (!vsir_program_iterator_insert_after(it, count))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    sincos = vsir_program_iterator_current(it);

    /* Save the source in a SSA in case a destination collides with the source. */
    mov = vsir_program_iterator_next(it);
    if (!(vsir_instruction_init_with_params(program, mov, &sincos->location, VSIR_OP_MOV, 1, 1)))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    mov->src[0] = sincos->src[0];

    /* Set the source swizzle to replicate the first component. */
    s = vsir_swizzle_get_component(sincos->src->swizzle, 0);
    mov->src[0].swizzle = vkd3d_shader_create_swizzle(s, s, s, s);

    vsir_dst_operand_init_ssa_scalar(&mov->dst[0], program->ssa_count, sincos->src[0].reg.data_type);

    if (sincos->dst->write_mask & VKD3DSP_WRITEMASK_1)
    {
        ins = vsir_program_iterator_next(it);

        if (!(vsir_instruction_init_with_params(program, ins, &sincos->location, VSIR_OP_SIN, 1, 1)))
            return VKD3D_ERROR_OUT_OF_MEMORY;

        ins->flags = sincos->flags;

        vsir_src_operand_init_ssa_scalar(&ins->src[0], program->ssa_count, sincos->src[0].reg.data_type);

        ins->dst[0] = *sincos->dst;
        ins->dst[0].write_mask = VKD3DSP_WRITEMASK_1;
    }

    if (sincos->dst->write_mask & VKD3DSP_WRITEMASK_0)
    {
        ins = vsir_program_iterator_next(it);

        if (!(vsir_instruction_init_with_params(program, ins, &sincos->location, VSIR_OP_COS, 1, 1)))
            return VKD3D_ERROR_OUT_OF_MEMORY;

        ins->flags = sincos->flags;

        vsir_src_operand_init_ssa_scalar(&ins->src[0], program->ssa_count, sincos->src[0].reg.data_type);

        ins->dst[0] = *sincos->dst;
        ins->dst[0].write_mask = VKD3DSP_WRITEMASK_0;
    }

    vkd3d_shader_instruction_make_nop(sincos);
    ++program->ssa_count;

    return VKD3D_OK;
}

static enum vkd3d_result vsir_program_lower_sm4_sincos(struct vsir_program *program,
        struct vsir_program_iterator *it, struct vsir_transformation_context *ctx)
{
    struct vkd3d_shader_instruction *ins, *mov, *sincos;
    unsigned int count = 1;

    sincos = vsir_program_iterator_current(it);

    if (sincos->dst_count != 2)
    {
        vkd3d_shader_error(ctx->message_context, &sincos->location,
                VKD3D_SHADER_ERROR_VSIR_INVALID_DEST_COUNT,
                "Internal compiler error: invalid destination count %zu for SINCOS.",
                sincos->dst_count);
        return VKD3D_ERROR;
    }

    if (sincos->dst[0].reg.type != VSIR_REGISTER_NULL)
        ++count;
    if (sincos->dst[1].reg.type != VSIR_REGISTER_NULL)
        ++count;

    if (!vsir_program_iterator_insert_after(it, count))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    sincos = vsir_program_iterator_current(it);

    /* Save the source in a SSA in case a destination collides with the source. */
    mov = vsir_program_iterator_next(it);
    if (!(vsir_instruction_init_with_params(program, mov, &sincos->location, VSIR_OP_MOV, 1, 1)))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    mov->src[0] = sincos->src[0];
    vsir_dst_operand_init_ssa(&mov->dst[0], program->ssa_count,
            sincos->src[0].reg.data_type, sincos->src[0].reg.dimension);

    if (sincos->dst[0].reg.type != VSIR_REGISTER_NULL)
    {
        ins = vsir_program_iterator_next(it);

        if (!(vsir_instruction_init_with_params(program, ins, &sincos->location, VSIR_OP_SIN, 1, 1)))
            return VKD3D_ERROR_OUT_OF_MEMORY;

        ins->flags = sincos->flags;

        vsir_src_operand_init_ssa(&ins->src[0], program->ssa_count,
                sincos->src[0].reg.data_type, sincos->src[0].reg.dimension);
        ins->dst[0] = sincos->dst[0];
    }

    if (sincos->dst[1].reg.type != VSIR_REGISTER_NULL)
    {
        ins = vsir_program_iterator_next(it);

        if (!(vsir_instruction_init_with_params(program, ins, &sincos->location, VSIR_OP_COS, 1, 1)))
            return VKD3D_ERROR_OUT_OF_MEMORY;

        ins->flags = sincos->flags;

        vsir_src_operand_init_ssa(&ins->src[0], program->ssa_count,
                sincos->src[0].reg.data_type, sincos->src[0].reg.dimension);
        ins->dst[0] = sincos->dst[1];
    }

    vkd3d_shader_instruction_make_nop(sincos);
    ++program->ssa_count;

    return VKD3D_OK;
}

static enum vkd3d_result vsir_program_lower_swapc(struct vsir_program *program,
        struct vsir_program_iterator *swapc, struct vsir_transformation_context *ctx)
{
    struct vkd3d_shader_instruction *ins = vsir_program_iterator_current(swapc);
    const struct vkd3d_shader_location location = ins->location;
    const struct vsir_src_operand *src = ins->src;
    const struct vsir_dst_operand *dst = ins->dst;
    unsigned int mov_start, count = 2;
    struct vsir_program_iterator it;

    /* swapc DST0, DST1, SRC0, SRC1, SRC2
     *      ->
     * mov srS0, SRC0
     * mov srS1, SRC1
     * mov srS2, SRC2
     * movc DST0, srS0, srS2, srS1
     * movc DST1, srS0, srS1, srS2 */

    if (ins->dst_count != 2)
    {
        vkd3d_shader_error(ctx->message_context, &ins->location, VKD3D_SHADER_ERROR_VSIR_INVALID_DEST_COUNT,
                "Internal compiler error: invalid destination count %zu for SWAPC.", ins->dst_count);
        return VKD3D_ERROR;
    }

    if (dst[0].reg.type != VSIR_REGISTER_NULL)
        ++count;
    if (dst[1].reg.type != VSIR_REGISTER_NULL)
        ++count;

    if (!(ins = vsir_program_iterator_insert_before(swapc, &it, count)))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    /* Save the sources in SSAs in case a destination collides with them. */
    mov_start = program->ssa_count;
    for (unsigned int i = 0; i < 3; ++i)
    {
        if (!(vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_MOV, 1, 1)))
            goto fail;

        ins->src[0] = src[i];
        vsir_dst_operand_init_ssa(&ins->dst[0], mov_start + i, src[i].reg.data_type, src[i].reg.dimension);
        ++program->ssa_count;

        ins = vsir_program_iterator_next(&it);
    }

    if (dst[0].reg.type != VSIR_REGISTER_NULL)
    {
        if (!(vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_MOVC, 1, 3)))
            goto fail;

        ins->dst[0] = dst[0];

        vsir_src_operand_init_ssa(&ins->src[0], mov_start, src[0].reg.data_type, src[0].reg.dimension);
        vsir_src_operand_init_ssa(&ins->src[1], mov_start + 2, src[2].reg.data_type, src[2].reg.dimension);
        vsir_src_operand_init_ssa(&ins->src[2], mov_start + 1, src[1].reg.data_type, src[1].reg.dimension);

        ins = vsir_program_iterator_next(&it);
    }

    if (dst[1].reg.type != VSIR_REGISTER_NULL)
    {

        if (!(vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_MOVC, 1, 3)))
            goto fail;

        ins->dst[0] = dst[1];

        vsir_src_operand_init_ssa(&ins->src[0], mov_start, src[0].reg.data_type, src[0].reg.dimension);
        vsir_src_operand_init_ssa(&ins->src[1], mov_start + 1, src[1].reg.data_type, src[1].reg.dimension);
        vsir_src_operand_init_ssa(&ins->src[2], mov_start + 2, src[2].reg.data_type, src[2].reg.dimension);
    }

    return VKD3D_OK;

fail:
    vsir_program_iterator_nop_range(&it, swapc, &location);

    return VKD3D_ERROR_OUT_OF_MEMORY;
}

static enum vkd3d_result vsir_program_lower_texcrd(struct vsir_program *program,
        struct vkd3d_shader_instruction *ins, struct vkd3d_shader_message_context *message_context)
{
    /* texcrd DST, t# -> mov DST, t# */
    ins->opcode = VSIR_OP_MOV;
    return VKD3D_OK;
}

static enum vkd3d_result vsir_program_lower_texdepth(struct vsir_program *program,
        struct vsir_program_iterator *texdepth, struct vkd3d_shader_message_context *message_context)
{
    struct vkd3d_shader_instruction *ins = vsir_program_iterator_current(texdepth);
    const struct vkd3d_shader_location location = ins->location;
    uint32_t ssa_eq, ssa_div, ssa_sat;
    struct vsir_program_iterator it;

    /* texdepth r5
     *      ->
     * eq srEQ, r5.y, 0.0
     * div srDIV, r5.x, r5.y
     * saturate srSAT, srDIV
     * movc oDepth, srEQ, 1.0, srSAT */

    if (!(ins = vsir_program_iterator_insert_before(texdepth, &it, 3)))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_EQO, 1, 2))
        goto fail;
    ssa_eq = program->ssa_count++;
    vsir_dst_operand_init_ssa_bool(&ins->dst[0], ssa_eq);
    vsir_src_operand_init_temp_f32v4(&ins->src[0], 5);
    ins->src[0].swizzle = VKD3D_SHADER_SWIZZLE(Y, Y, Y, Y);
    vsir_src_operand_init_const_f32(&ins->src[1], 0.0f);

    ins = vsir_program_iterator_next(&it);
    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_DIV, 1, 2))
        goto fail;
    ssa_div = program->ssa_count++;
    vsir_dst_operand_init_ssa_f32(&ins->dst[0], ssa_div);
    vsir_src_operand_init_temp_f32v4(&ins->src[0], 5);
    ins->src[0].swizzle = VKD3D_SHADER_SWIZZLE(X, X, X, X);
    vsir_src_operand_init_temp_f32v4(&ins->src[1], 5);
    ins->src[1].swizzle = VKD3D_SHADER_SWIZZLE(Y, Y, Y, Y);

    ins = vsir_program_iterator_next(&it);
    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_SATURATE, 1, 1))
        goto fail;
    ssa_sat = program->ssa_count++;
    vsir_dst_operand_init_ssa_f32(&ins->dst[0], ssa_sat);
    vsir_src_operand_init_ssa_f32(&ins->src[0], ssa_div);

    ins = vsir_program_iterator_next(&it);
    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_MOVC, 1, 3))
        goto fail;
    vsir_dst_operand_init(&ins->dst[0], VSIR_REGISTER_DEPTHOUT, VSIR_DATA_F32, 0);
    ins->dst[0].reg.dimension = VSIR_DIMENSION_SCALAR;
    vsir_src_operand_init_ssa_bool(&ins->src[0], ssa_eq);
    vsir_src_operand_init_const_f32(&ins->src[1], 1.0f);
    vsir_src_operand_init_ssa_f32(&ins->src[2], ssa_sat);

    bitmap_set(program->io_dcls, VSIR_REGISTER_DEPTHOUT);
    return VKD3D_OK;

fail:
    vsir_program_iterator_nop_range(&it, texdepth, &location);

    return VKD3D_ERROR_OUT_OF_MEMORY;
}

static enum vkd3d_result vsir_program_lower_texld_sm1(struct vsir_program *program,
        struct vkd3d_shader_instruction *ins, struct vkd3d_shader_message_context *message_context)
{
    unsigned int idx = ins->dst[0].reg.idx[0].offset;
    const struct vsir_descriptor *sampler;
    struct vsir_src_operand *srcs;

    /* texld DST, t# -> sample DST, t#, resource#, sampler# */

    if (!(srcs = vsir_program_get_src_operands(program, 4)))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    /* Note we run before I/O normalization. */
    srcs[0] = ins->src[0];
    vsir_src_operand_init_resource(&srcs[1], idx, idx);
    vsir_src_operand_init_sampler(&srcs[2], idx, idx);

    sampler = vkd3d_shader_find_descriptor(&program->descriptors, VKD3D_SHADER_DESCRIPTOR_TYPE_SAMPLER, idx);
    if (sampler->flags & VKD3D_SHADER_DESCRIPTOR_INFO_FLAG_SAMPLER_COMPARISON_MODE)
    {
        enum vkd3d_shader_swizzle_component ref = vsir_swizzle_get_component(srcs[0].swizzle, 2);

        ins->opcode = VSIR_OP_SAMPLE_C;
        ins->src = srcs;
        ins->src_count = 4;

        srcs[1].swizzle = VKD3D_SHADER_SWIZZLE(X, X, X, X);

        srcs[3] = srcs[0];
        srcs[3].swizzle = vkd3d_shader_create_swizzle(ref, ref, ref, ref);
    }
    else
    {
        ins->opcode = VSIR_OP_SAMPLE;
        ins->src = srcs;
        ins->src_count = 3;
    }

    return VKD3D_OK;
}

static enum vkd3d_result vsir_program_lower_texldp(struct vsir_program *program,
        struct vsir_program_iterator *it, unsigned int *tmp_idx)
{
    struct vkd3d_shader_instruction *div_ins, *tex, *tex_ins;
    struct vsir_program_iterator it2;
    unsigned int w_comp;

    tex = vsir_program_iterator_current(it);

    w_comp = vsir_swizzle_get_component(tex->src[0].swizzle, 3);

    if (!vsir_program_iterator_insert_after(it, 2))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    tex = vsir_program_iterator_current(it);

    if (*tmp_idx == ~0u)
        *tmp_idx = program->temp_count++;

    /* Do not increment `it', because we need to scan the generated instructions
     * again to lower TEXLD. */
    it2 = *it;
    div_ins = vsir_program_iterator_next(&it2);
    tex_ins = vsir_program_iterator_next(&it2);

    if (!vsir_instruction_init_with_params(program, div_ins, &tex->location, VSIR_OP_DIV, 1, 2))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    vsir_dst_operand_init(&div_ins->dst[0], VSIR_REGISTER_TEMP, VSIR_DATA_F32, 1);
    div_ins->dst[0].reg.dimension = VSIR_DIMENSION_VEC4;
    div_ins->dst[0].reg.idx[0].offset = *tmp_idx;
    div_ins->dst[0].write_mask = VKD3DSP_WRITEMASK_ALL;

    div_ins->src[0] = tex->src[0];

    div_ins->src[1] = tex->src[0];
    div_ins->src[1].swizzle = vkd3d_shader_create_swizzle(w_comp, w_comp, w_comp, w_comp);

    if (!vsir_instruction_init_with_params(program, tex_ins, &tex->location, VSIR_OP_TEXLD, 1, 2))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    tex_ins->dst[0] = tex->dst[0];

    tex_ins->src[0].reg = div_ins->dst[0].reg;
    tex_ins->src[0].swizzle = VKD3D_SHADER_NO_SWIZZLE;

    tex_ins->src[1] = tex->src[1];

    vkd3d_shader_instruction_make_nop(tex);

    return VKD3D_OK;
}

static enum vkd3d_result vsir_program_lower_texld(struct vsir_program *program,
        struct vkd3d_shader_instruction *tex, struct vkd3d_shader_message_context *message_context)
{
    unsigned int idx = tex->src[1].reg.idx[0].offset;
    const struct vsir_descriptor *sampler;
    struct vsir_src_operand *srcs;

    VKD3D_ASSERT(tex->src[1].reg.idx_count == 1);
    VKD3D_ASSERT(!tex->src[1].reg.idx[0].rel_addr);

    if (!(srcs = vsir_program_get_src_operands(program, 4)))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    srcs[0] = tex->src[0];
    vsir_src_operand_init_resource(&srcs[1], idx, idx);
    vsir_src_operand_init_sampler(&srcs[2], idx, idx);

    sampler = vkd3d_shader_find_descriptor(&program->descriptors, VKD3D_SHADER_DESCRIPTOR_TYPE_SAMPLER, idx);
    if (sampler->flags & VKD3D_SHADER_DESCRIPTOR_INFO_FLAG_SAMPLER_COMPARISON_MODE)
    {
        enum vkd3d_shader_swizzle_component ref = vsir_swizzle_get_component(srcs[0].swizzle, 2);

        tex->opcode = VSIR_OP_SAMPLE_C;
        tex->src = srcs;
        tex->src_count = 4;

        srcs[1].swizzle = VKD3D_SHADER_SWIZZLE(X, X, X, X);

        srcs[3] = srcs[0];
        srcs[3].swizzle = vkd3d_shader_create_swizzle(ref, ref, ref, ref);
    }
    else if (!tex->flags)
    {
        tex->opcode = VSIR_OP_SAMPLE;
        tex->src = srcs;
        tex->src_count = 3;
    }
    else if (tex->flags == VKD3DSI_TEXLD_BIAS)
    {
        enum vkd3d_shader_swizzle_component w = vsir_swizzle_get_component(srcs[0].swizzle, 3);

        tex->opcode = VSIR_OP_SAMPLE_B;
        tex->src = srcs;
        tex->src_count = 4;

        srcs[3] = tex->src[0];
        srcs[3].swizzle = vkd3d_shader_create_swizzle(w, w, w, w);
    }
    else
    {
        vkd3d_shader_error(message_context, &tex->location,
                VKD3D_SHADER_ERROR_VSIR_NOT_IMPLEMENTED, "Unhandled tex flags %#x.", tex->flags);
        return VKD3D_ERROR_NOT_IMPLEMENTED;
    }

    return VKD3D_OK;
}

static enum vkd3d_result vsir_program_lower_texldd(struct vsir_program *program,
        struct vkd3d_shader_instruction *texldd)
{
    unsigned int idx = texldd->src[1].reg.idx[0].offset;
    struct vsir_src_operand *srcs;

    VKD3D_ASSERT(texldd->src[1].reg.idx_count == 1);
    VKD3D_ASSERT(!texldd->src[1].reg.idx[0].rel_addr);

    if (!(srcs = vsir_program_get_src_operands(program, 5)))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    srcs[0] = texldd->src[0];
    vsir_src_operand_init_resource(&srcs[1], idx, idx);
    vsir_src_operand_init_sampler(&srcs[2], idx, idx);
    srcs[3] = texldd->src[2];
    srcs[4] = texldd->src[3];

    texldd->opcode = VSIR_OP_SAMPLE_GRAD;
    texldd->src = srcs;
    texldd->src_count = 5;

    return VKD3D_OK;
}

static enum vkd3d_result vsir_program_lower_texldl(struct vsir_program *program,
        struct vkd3d_shader_instruction *texldl)
{
    unsigned int idx = texldl->src[1].reg.idx[0].offset;
    enum vkd3d_shader_swizzle_component w;
    struct vsir_src_operand *srcs;

    VKD3D_ASSERT(texldl->src[1].reg.idx_count == 1);
    VKD3D_ASSERT(!texldl->src[1].reg.idx[0].rel_addr);

    if (!(srcs = vsir_program_get_src_operands(program, 4)))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    srcs[0] = texldl->src[0];
    vsir_src_operand_init_resource(&srcs[1], idx, idx);
    vsir_src_operand_init_sampler(&srcs[2], idx, idx);

    texldl->opcode = VSIR_OP_SAMPLE_LOD;
    texldl->src = srcs;
    texldl->src_count = 4;

    w = vsir_swizzle_get_component(srcs[0].swizzle, 3);
    srcs[3] = texldl->src[0];
    srcs[3].swizzle = vkd3d_shader_create_swizzle(w, w, w, w);

    return VKD3D_OK;
}

static bool is_texture_projected(const struct vsir_program *program,
        struct vkd3d_shader_message_context *message_context, unsigned int index)
{
    const struct vkd3d_shader_parameter1 *parameter;

    if (!(parameter = vsir_program_get_parameter(program, VKD3D_SHADER_PARAMETER_NAME_PROJECTED_TEXTURE_MASK)))
        return false;

    if (parameter->type != VKD3D_SHADER_PARAMETER_TYPE_IMMEDIATE_CONSTANT)
    {
        vkd3d_shader_error(message_context, NULL, VKD3D_SHADER_ERROR_VSIR_NOT_IMPLEMENTED,
                "Unsupported projected texture mask parameter type %#x.", parameter->type);
        return false;
    }

    if (parameter->data_type != VKD3D_SHADER_PARAMETER_DATA_TYPE_UINT32)
    {
        vkd3d_shader_error(message_context, NULL, VKD3D_SHADER_ERROR_VSIR_INVALID_DATA_TYPE,
                "Invalid projected texture mask parameter data type %#x.", parameter->data_type);
        return false;
    }

    return parameter->u.immediate_constant.u.u32 & (1u << index);
}

static enum vkd3d_result vsir_program_lower_tex(struct vsir_program *program,
        struct vsir_program_iterator *it, struct vkd3d_shader_message_context *message_context)
{
    struct vkd3d_shader_instruction *ins = vsir_program_iterator_current(it);
    const struct vkd3d_shader_location location = ins->location;
    unsigned int idxN = ins->dst[0].reg.idx[0].offset, idxM;
    const struct vsir_descriptor *sampler;
    struct vsir_src_operand *srcs;
    uint32_t coords_swizzle;

    /* tex tN            -> sample tN, tN, resourceN, samplerN
     * texreg2ar tN, tM  -> sample tN, tM.wx, resourceN, samplerN
     * texreg2gb tN, tM  -> sample tN, tM.yz, resourceN, samplerN
     * texreg2rgb tN, tM -> sample tN, tM.xyz, resourceN, samplerN
     *
     * Note that the tN destination will subsequently be turned into a temp.
     */

    switch (ins->opcode)
    {
        case VSIR_OP_TEX:
            idxM = idxN;
            coords_swizzle = VKD3D_SHADER_SWIZZLE(X, Y, Z, W);
            break;

        case VSIR_OP_TEXREG2AR:
            idxM = ins->src[0].reg.idx[0].offset;
            coords_swizzle = VKD3D_SHADER_SWIZZLE(W, X, X, X);
            break;

        case VSIR_OP_TEXREG2GB:
            idxM = ins->src[0].reg.idx[0].offset;
            coords_swizzle = VKD3D_SHADER_SWIZZLE(Y, Z, X, X);
            break;

        case VSIR_OP_TEXREG2RGB:
            idxM = ins->src[0].reg.idx[0].offset;
            coords_swizzle = VKD3D_SHADER_SWIZZLE(X, Y, Z, X);
            break;

        default:
            vkd3d_unreachable();
    }

    /* We run before I/O normalization. */
    VKD3D_ASSERT(program->normalisation_level < VSIR_NORMALISED_SM6);

    if (!(srcs = vsir_program_get_src_operands(program, 4)))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    if (ins->opcode == VSIR_OP_TEX && is_texture_projected(program, message_context, idxN))
    {
        struct vsir_dst_operand *dst = ins->dst;
        uint32_t coords = program->ssa_count++;

        /* div sr0, tN, tN.w */

        if (!vsir_program_iterator_insert_after(it, 1))
            return VKD3D_ERROR_OUT_OF_MEMORY;

        ins = vsir_program_iterator_current(it);
        if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_DIV, 1, 2))
            return VKD3D_ERROR_OUT_OF_MEMORY;
        vsir_dst_operand_init_ssa_f32v4(&ins->dst[0], coords);
        vsir_src_operand_init(&ins->src[0], VSIR_REGISTER_TEXTURE, VSIR_DATA_F32, 1);
        ins->src[0].reg.idx[0].offset = idxM;
        ins->src[0].reg.dimension = VSIR_DIMENSION_VEC4;
        ins->src[0].swizzle = VKD3D_SHADER_NO_SWIZZLE;
        ins->src[1] = ins->src[0];
        ins->src[1].swizzle = VKD3D_SHADER_SWIZZLE(W, W, W, W);

        ins = vsir_program_iterator_next(it);
        vsir_instruction_init(ins, &location, VSIR_OP_SAMPLE);
        ins->dst_count = 1;
        ins->dst = dst;
        vsir_src_operand_init_ssa_f32v4(&srcs[0], coords);
    }
    else
    {
        vsir_src_operand_init(&srcs[0], VSIR_REGISTER_TEXTURE, VSIR_DATA_F32, 1);
        srcs[0].reg.idx[0].offset = idxM;
        srcs[0].reg.dimension = VSIR_DIMENSION_VEC4;
        srcs[0].swizzle = coords_swizzle;
    }

    vsir_src_operand_init_resource(&srcs[1], idxN, idxN);
    vsir_src_operand_init_sampler(&srcs[2], idxN, idxN);

    sampler = vkd3d_shader_find_descriptor(&program->descriptors, VKD3D_SHADER_DESCRIPTOR_TYPE_SAMPLER, idxN);
    if (ins->opcode == VSIR_OP_TEX && sampler->flags & VKD3D_SHADER_DESCRIPTOR_INFO_FLAG_SAMPLER_COMPARISON_MODE)
    {
        ins->opcode = VSIR_OP_SAMPLE_C;
        ins->src = srcs;
        ins->src_count = 4;

        srcs[1].swizzle = VKD3D_SHADER_SWIZZLE(X, X, X, X);

        srcs[3] = srcs[0];
        srcs[3].swizzle = VKD3D_SHADER_SWIZZLE(Z, Z, Z, Z);
    }
    else
    {
        ins->opcode = VSIR_OP_SAMPLE;
        ins->src = srcs;
        ins->src_count = 3;
    }

    return VKD3D_OK;
}

static enum vkd3d_result vsir_program_lower_texcoord(struct vsir_program *program,
        struct vkd3d_shader_instruction *ins)
{
    unsigned int idx = ins->dst[0].reg.idx[0].offset;
    struct vsir_src_operand *srcs;

    /* texcoord t# -> saturate t#, t#
     * Note that the t# destination will subsequently be turned into a temp. */

    /* We run before I/O normalization. */
    VKD3D_ASSERT(program->normalisation_level < VSIR_NORMALISED_SM6);

    if (!(srcs = vsir_program_get_src_operands(program, 1)))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    vsir_src_operand_init(&srcs[0], VSIR_REGISTER_TEXTURE, VSIR_DATA_F32, 1);
    srcs[0].reg.idx[0].offset = idx;
    srcs[0].reg.dimension = VSIR_DIMENSION_VEC4;
    srcs[0].swizzle = VKD3D_SHADER_NO_SWIZZLE;

    ins->opcode = VSIR_OP_SATURATE;
    ins->src = srcs;
    ins->src_count = 1;

    return VKD3D_OK;
}

static struct vkd3d_shader_instruction *generate_bump_coords(struct vsir_program *program,
        struct vsir_program_iterator *it, uint32_t idx, const struct vsir_src_operand *coords,
        const struct vsir_src_operand *perturbation, const struct vkd3d_shader_location *loc)
{
    struct vkd3d_shader_instruction *ins;
    uint32_t ssa_temp, ssa_coords;

    /* We generate the following code:
     *
     * mad    srTMP.xy, PERTURBATION.xx, BUMP_MATRIX#.xy, COORDS.xy
     * mad srCOORDS.xy, PERTURBATION.yy, BUMP_MATRIX#.zw, srTMP.xy
     */

    ssa_temp = program->ssa_count++;
    ssa_coords = program->ssa_count++;

    ins = vsir_program_iterator_current(it);
    if (!vsir_instruction_init_with_params(program, ins, loc, VSIR_OP_MAD, 1, 3))
        return false;
    vsir_dst_operand_init_ssa_f32v4(&ins->dst[0], ssa_temp);
    ins->dst[0].write_mask = VKD3DSP_WRITEMASK_0 | VKD3DSP_WRITEMASK_1;
    ins->src[0] = *perturbation;
    ins->src[0].swizzle = vsir_combine_swizzles(perturbation->swizzle, VKD3D_SHADER_SWIZZLE(X, X, X, X));
    vsir_src_operand_init_parameter_vec4(&ins->src[1], VKD3D_SHADER_PARAMETER_NAME_BUMP_MATRIX_0 + idx, VSIR_DATA_F32);
    ins->src[2] = *coords;
    /* Copy rel_addrs in copy of *perturbation, to avoid multiple owners. */
    if (!vsir_operand_clone_indirect_indices(&ins->src[0].reg, program))
        return false;

    ins = vsir_program_iterator_next(it);
    if (!vsir_instruction_init_with_params(program, ins, loc, VSIR_OP_MAD, 1, 3))
        return false;
    vsir_dst_operand_init_ssa_f32v4(&ins->dst[0], ssa_coords);
    ins->dst[0].write_mask = VKD3DSP_WRITEMASK_0 | VKD3DSP_WRITEMASK_1;
    ins->src[0] = *perturbation;
    ins->src[0].swizzle = vsir_combine_swizzles(perturbation->swizzle, VKD3D_SHADER_SWIZZLE(Y, Y, Y, Y));
    vsir_src_operand_init_parameter_vec4(&ins->src[1], VKD3D_SHADER_PARAMETER_NAME_BUMP_MATRIX_0 + idx, VSIR_DATA_F32);
    ins->src[1].swizzle = VKD3D_SHADER_SWIZZLE(Z, W, W, W);
    vsir_src_operand_init_ssa_f32v4(&ins->src[2], ssa_temp);
    ins->src[2].swizzle = VKD3D_SHADER_SWIZZLE(X, Y, Y, Y);
    /* Copy rel_addrs in copy of *perturbation, to avoid multiple owners. */
    if (!vsir_operand_clone_indirect_indices(&ins->src[0].reg, program))
        return false;

    return ins;
}

static enum vkd3d_result vsir_program_lower_bem(struct vsir_program *program, struct vsir_program_iterator *it)
{
    struct vkd3d_shader_instruction *ins = vsir_program_iterator_current(it);
    const struct vkd3d_shader_location location = ins->location;
    const struct vsir_src_operand *src = ins->src;
    const struct vsir_dst_operand *dst = ins->dst;

    /* bem DST.xy, SRC0, SRC1
     *      ->
     * mad srTMP.xy, SRC1.xx, BUMP_MATRIX#.xy, SRC0.xy
     * mad   DST.xy, SRC1.yy, BUMP_MATRIX#.zw, srTMP.xy */

    if (!vsir_program_iterator_insert_after(it, 1))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    if (!(ins = generate_bump_coords(program, it, dst[0].reg.idx[0].offset, &src[0], &src[1], &location)))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    ins->dst[0] = dst[0];
    return VKD3D_OK;
}

static enum vkd3d_result vsir_program_lower_rep(struct vsir_program *program, struct vsir_program_iterator *rep)
{
    struct vkd3d_shader_instruction *ins = vsir_program_iterator_current(rep);
    struct vkd3d_shader_location location = ins->location;
    const struct vsir_src_operand *src = ins->src;
    unsigned int iter_id = program->temp_count++;
    struct vsir_program_iterator it;

    /* rep SRC0
     *      ->
     * mov rITER, SRC0
     * loop
     *     breakp_z rITER
     *     iadd rITER, rITER, -1 */

    /* NOTE: `endrep -> endloop` is done by another pass. */

    if (!(ins = vsir_program_iterator_insert_before(rep, &it, 3)))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_MOV, 1, 1))
        goto fail;
    ins->src[0] = src[0];
    vsir_dst_operand_init_temp_u32(&ins->dst[0], iter_id);

    ins = vsir_program_iterator_next(&it);
    vsir_instruction_init(ins, &location, VSIR_OP_LOOP);

    ins = vsir_program_iterator_next(&it);
    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_BREAKP, 0, 1))
        goto fail;
    ins->flags = VKD3D_SHADER_CONDITIONAL_OP_Z;
    vsir_src_operand_init_temp_u32(&ins->src[0], iter_id);

    ins = vsir_program_iterator_next(&it);
    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_IADD, 1, 2))
        goto fail;
    vsir_dst_operand_init_temp_u32(&ins->dst[0], iter_id);
    vsir_src_operand_init_temp_u32(&ins->src[0], iter_id);
    vsir_src_operand_init_const_u32(&ins->src[1], ~0u);

    return VKD3D_OK;

fail:
    vsir_program_iterator_nop_range(&it, rep, &location);

    return VKD3D_ERROR_OUT_OF_MEMORY;
}

static bool vsir_operand_replace_loop_register_with_temp(struct vsir_operand *reg,
        struct vsir_program *program, unsigned int idxtemp_idx, unsigned int temp_id)
{
    if (reg->type == VSIR_REGISTER_LOOP)
    {
        reg->type = VSIR_REGISTER_TEMP;
        reg->idx_count = 1;
        reg->idx[0].offset = temp_id;
        reg->idx[0].rel_addr = NULL;
        return true;
    }

    if (reg->idx[0].rel_addr && reg->idx[0].rel_addr->reg.type == VSIR_REGISTER_LOOP)
    {
        if (!vsir_operand_clone_indirect_indices(reg, program))
            return false;
        if (reg->type == VSIR_REGISTER_INPUT)
        {
            reg->type = VSIR_REGISTER_IDXTEMP;
            reg->idx_count = 2;
            reg->idx[1].offset = reg->idx[0].offset;
            reg->idx[1].rel_addr = reg->idx[0].rel_addr;
            vsir_src_operand_init_temp_u32(reg->idx[1].rel_addr, temp_id);
            reg->idx[0].offset = idxtemp_idx;
            reg->idx[0].rel_addr = NULL;
        }
        else
        {
            vsir_src_operand_init_temp_u32(reg->idx[0].rel_addr, temp_id);
        }
    }

    return true;
}

static enum vkd3d_result vsir_program_lower_loop(struct vsir_program *program,
        struct vsir_program_iterator *loop, unsigned int idxtmp_idx)
{
    struct vkd3d_shader_instruction *ins = vsir_program_iterator_current(loop);
    struct vkd3d_shader_location location = ins->location;
    const struct vsir_src_operand *src = ins->src;
    unsigned int iter_id, neg_id, val_id;
    struct vsir_program_iterator it;
    unsigned int depth = 1;
    unsigned int i;

    /* loop aL, SRC1
     *   <instructions, using aL>
     * endloop
     *      ->
     * mov rITER.x, SRC1.x
     * ineg srNEG, SRC1.z
     * iadd rVAL.x, SRC1.y, srNEG
     * loop
     *     breakp_z rITER.x
     *     iadd rITER.x, rITER.x, -1
     *     iadd rVAL.x, rVAL.x, SRC1.z
     *     <instructions, replacing
     *         aL -> rVAL.x
     *         vN[aL] -> xIDXTEMP[rVAL.x]
     *     >
     * endloop
     */

    VKD3D_ASSERT(ins->src_count == 2);

    if (!(ins = vsir_program_iterator_insert_before(loop, &it, 6)))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_MOV, 1, 1))
        goto fail;
    iter_id = program->temp_count++;
    vsir_dst_operand_init_temp_u32(&ins->dst[0], iter_id);
    ins->src[0] = src[1];
    ins->src[0].swizzle = vsir_combine_swizzles(src[1].swizzle, VKD3D_SHADER_SWIZZLE(X, X, X, X));

    ins = vsir_program_iterator_next(&it);
    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_INEG, 1, 1))
        goto fail;
    neg_id = program->ssa_count++;
    vsir_dst_operand_init_ssa_scalar(&ins->dst[0], neg_id, src[1].reg.data_type);
    ins->src[0] = src[1];
    ins->src[0].swizzle = vsir_combine_swizzles(src[1].swizzle, VKD3D_SHADER_SWIZZLE(Z, Z, Z, Z));

    ins = vsir_program_iterator_next(&it);
    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_IADD, 1, 2))
        goto fail;
    val_id = program->temp_count++;
    vsir_dst_operand_init_temp_u32(&ins->dst[0], val_id);
    ins->src[0] = src[1];
    ins->src[0].swizzle = vsir_combine_swizzles(src[1].swizzle, VKD3D_SHADER_SWIZZLE(Y, Y, Y, Y));
    vsir_src_operand_init_ssa_scalar(&ins->src[1], neg_id, src[1].reg.data_type);

    ins = vsir_program_iterator_next(&it);
    vsir_instruction_init(ins, &location, VSIR_OP_LOOP);

    ins = vsir_program_iterator_next(&it);
    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_BREAKP, 0, 1))
        goto fail;
    ins->flags = VKD3D_SHADER_CONDITIONAL_OP_Z;
    vsir_src_operand_init_temp_u32(&ins->src[0], iter_id);

    ins = vsir_program_iterator_next(&it);
    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_IADD, 1, 2))
        goto fail;
    vsir_dst_operand_init_temp_u32(&ins->dst[0], iter_id);
    vsir_src_operand_init_temp_u32(&ins->src[0], iter_id);
    vsir_src_operand_init_const_u32(&ins->src[1], ~0u);

    ins = vsir_program_iterator_next(&it);
    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_IADD, 1, 2))
        goto fail;
    vsir_dst_operand_init_temp_u32(&ins->dst[0], val_id);
    vsir_src_operand_init_temp_u32(&ins->src[0], val_id);
    ins->src[1] = src[1];
    ins->src[1].swizzle = vsir_combine_swizzles(src[1].swizzle, VKD3D_SHADER_SWIZZLE(Z, Z, Z, Z));

    for (ins = vsir_program_iterator_next(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        if (ins->opcode == VSIR_OP_LOOP)
        {
            ++depth;
            continue;
        }

        if (ins->opcode == VSIR_OP_ENDLOOP)
        {
            --depth;
            if (!depth)
                break;
            continue;
        }

        if (depth != 1)
            continue;

        for (i = 0; i < ins->dst_count; ++i)
        {
            if (!vsir_operand_replace_loop_register_with_temp(&ins->dst[i].reg, program, idxtmp_idx, val_id))
                return VKD3D_ERROR_OUT_OF_MEMORY;
        }

        for (i = 0; i < ins->src_count; ++i)
        {
            if (!vsir_operand_replace_loop_register_with_temp(&ins->src[i].reg, program, idxtmp_idx, val_id))
                return VKD3D_ERROR_OUT_OF_MEMORY;
        }
    }

    return VKD3D_OK;

fail:
    vsir_program_iterator_nop_range(&it, loop, &location);

    return VKD3D_ERROR_OUT_OF_MEMORY;
}

static enum vkd3d_result vsir_program_lower_texbem(struct vsir_program *program,
        struct vsir_program_iterator *it, struct vkd3d_shader_message_context *message_context)
{
    struct vkd3d_shader_instruction *ins = vsir_program_iterator_current(it);
    const struct vkd3d_shader_location location = ins->location;
    bool is_texbeml = (ins->opcode == VSIR_OP_TEXBEML);
    unsigned int idx = ins->dst[0].reg.idx[0].offset;
    uint32_t ssa_coords, ssa_luminance, ssa_sample;
    const struct vsir_src_operand *src = ins->src;
    const struct vsir_descriptor *descriptor;
    struct vsir_src_operand orig_coords;
    bool projected;

    /* texbem t#, SRC
     *      ->
     * bem srCOORDS.xy, t#, SRC
     * texld t#, srCOORDS
     *      ->
     * mad    srTMP.xy, SRC.xx, BUMP_MATRIX#.xy, t#.xy
     * mad srCOORDS.xy, SRC.yy, BUMP_MATRIX#.zw, srTMP.xy
     * sample t#, srCOORDS, resource#, sampler#
     *
     * Luminance then adds:
     *
     * mad srLUM.x, SRC.z, BUMP_LUMINANCE_SCALE#, BUMP_LUMINANCE_OFFSET#
     * mul t#, t#, srLUM.xxxx
     *
     * If projecting, we replace srCOORDS calculation with
     *
     * div srPROJ, t#, t#.w
     * bem srCOORDS.xy, srPROJ.xy, SRC
     *
     * Note that the t# destination will subsequently be turned into a temp. */

    descriptor = vkd3d_shader_find_descriptor(&program->descriptors, VKD3D_SHADER_DESCRIPTOR_TYPE_SAMPLER, idx);
    if (descriptor->flags & VKD3D_SHADER_DESCRIPTOR_INFO_FLAG_SAMPLER_COMPARISON_MODE)
    {
        vkd3d_shader_error(message_context, &location, VKD3D_SHADER_ERROR_VSIR_NOT_IMPLEMENTED,
                "Unhandled TEXBEM(L) with a comparison sampler.");
        return VKD3D_ERROR_NOT_IMPLEMENTED;
    }

    descriptor = vkd3d_shader_find_descriptor(&program->descriptors, VKD3D_SHADER_DESCRIPTOR_TYPE_SRV, idx);
    if (descriptor->resource_type != VKD3D_SHADER_RESOURCE_TEXTURE_2D)
    {
        vkd3d_shader_error(message_context, &location, VKD3D_SHADER_ERROR_VSIR_NOT_IMPLEMENTED,
                "Unhandled TEXBEM(L) with resource dimension %#x.", descriptor->resource_type);
        return VKD3D_ERROR_NOT_IMPLEMENTED;
    }

    projected = is_texture_projected(program, message_context, idx);
    if (!vsir_program_iterator_insert_after(it, 2 + (is_texbeml ? 2 : 0) + (projected ? 1 : 0)))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    vsir_src_operand_init(&orig_coords, VSIR_REGISTER_TEXTURE, VSIR_DATA_F32, 1);
    orig_coords.reg.idx[0].offset = idx;
    orig_coords.reg.dimension = VSIR_DIMENSION_VEC4;
    orig_coords.swizzle = VKD3D_SHADER_NO_SWIZZLE;

    if (projected)
    {
        uint32_t ssa_proj = program->ssa_count++;

        ins = vsir_program_iterator_current(it);
        if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_DIV, 1, 2))
            return VKD3D_ERROR_OUT_OF_MEMORY;
        vsir_dst_operand_init_ssa_f32v4(&ins->dst[0], ssa_proj);
        ins->src[0] = orig_coords;
        ins->src[1] = ins->src[0];
        ins->src[1].swizzle = VKD3D_SHADER_SWIZZLE(W, W, W, W);

        vsir_src_operand_init_ssa_f32v4(&orig_coords, ssa_proj);

        vsir_program_iterator_next(it);
    }

    if (!(ins = generate_bump_coords(program, it, idx, &orig_coords, &src[0], &location)))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    ssa_coords = ins->dst[0].reg.idx[0].offset;

    ins = vsir_program_iterator_next(it);
    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_SAMPLE, 1, 3))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    vsir_dst_operand_init(&ins->dst[0], VSIR_REGISTER_TEXTURE, VSIR_DATA_F32, 1);
    ins->dst[0].reg.idx[0].offset = idx;
    ins->dst[0].reg.dimension = VSIR_DIMENSION_VEC4;
    ins->dst[0].write_mask = VKD3DSP_WRITEMASK_ALL;
    vsir_src_operand_init_ssa_f32v4(&ins->src[0], ssa_coords);
    ins->src[0].swizzle = VKD3D_SHADER_SWIZZLE(X, Y, Y, Y);
    vsir_src_operand_init_resource(&ins->src[1], idx, idx);
    vsir_src_operand_init_sampler(&ins->src[2], idx, idx);

    if (is_texbeml)
    {
        enum vkd3d_shader_swizzle_component z = vsir_swizzle_get_component(src[0].swizzle, 2);

        ssa_sample = program->ssa_count++;
        ssa_luminance = program->ssa_count++;

        /* Replace t# destination of the SAMPLE instruction with an SSA value. */
        vsir_dst_operand_init_ssa_f32v4(&ins->dst[0], ssa_sample);

        ins = vsir_program_iterator_next(it);
        if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_MAD, 1, 3))
            return VKD3D_ERROR_OUT_OF_MEMORY;
        vsir_dst_operand_init_ssa_f32v4(&ins->dst[0], ssa_luminance);
        ins->dst[0].write_mask = VKD3DSP_WRITEMASK_0;
        ins->src[0] = src[0];
        ins->src[0].swizzle = vkd3d_shader_create_swizzle(z, z, z, z);
        vsir_src_operand_init_parameter(&ins->src[1],
                VKD3D_SHADER_PARAMETER_NAME_BUMP_LUMINANCE_SCALE_0 + idx, VSIR_DATA_F32);
        vsir_src_operand_init_parameter(&ins->src[2],
                VKD3D_SHADER_PARAMETER_NAME_BUMP_LUMINANCE_OFFSET_0 + idx, VSIR_DATA_F32);
        /* Copy rel_addrs in additional use of SRC0, to avoid multiple owners. */
        if (!vsir_operand_clone_indirect_indices(&ins->src[0].reg, program))
            return VKD3D_ERROR_OUT_OF_MEMORY;

        ins = vsir_program_iterator_next(it);
        if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_MUL, 1, 2))
            return VKD3D_ERROR_OUT_OF_MEMORY;
        vsir_dst_operand_init(&ins->dst[0], VSIR_REGISTER_TEXTURE, VSIR_DATA_F32, 1);
        ins->dst[0].reg.idx[0].offset = idx;
        ins->dst[0].reg.dimension = VSIR_DIMENSION_VEC4;
        ins->dst[0].write_mask = VKD3DSP_WRITEMASK_ALL;
        vsir_src_operand_init_ssa_f32v4(&ins->src[0], ssa_sample);
        vsir_src_operand_init_ssa_f32v4(&ins->src[1], ssa_luminance);
        ins->src[1].swizzle = VKD3D_SHADER_SWIZZLE(X, X, X, X);
    }
    return VKD3D_OK;
}

static enum vkd3d_result vsir_program_lower_dcl_input(struct vsir_program *program,
        struct vkd3d_shader_instruction *ins, struct vsir_transformation_context *ctx)
{
    switch (ins->declaration.dst.reg.type)
    {
        case VSIR_REGISTER_INPUT:
        case VSIR_REGISTER_OUTPUT:
        case VSIR_REGISTER_PATCHCONST:
        case VSIR_REGISTER_INCONTROLPOINT:
        case VSIR_REGISTER_OUTCONTROLPOINT:
            break;

        case VSIR_REGISTER_PRIMID:
        case VSIR_REGISTER_FORKINSTID:
        case VSIR_REGISTER_JOININSTID:
        case VSIR_REGISTER_THREADID:
        case VSIR_REGISTER_THREADGROUPID:
        case VSIR_REGISTER_LOCALTHREADID:
        case VSIR_REGISTER_LOCALTHREADINDEX:
        case VSIR_REGISTER_COVERAGE:
        case VSIR_REGISTER_TESSCOORD:
        case VSIR_REGISTER_OUTPOINTID:
        case VSIR_REGISTER_GSINSTID:
        case VSIR_REGISTER_WAVELANECOUNT:
        case VSIR_REGISTER_WAVELANEINDEX:
            bitmap_set(program->io_dcls, ins->declaration.dst.reg.type);
            break;

        default:
            vkd3d_shader_error(ctx->message_context, &ins->location,
                    VKD3D_SHADER_ERROR_VSIR_INVALID_REGISTER_TYPE,
                    "Internal compiler error: invalid register type %#x for DCL_INPUT.",
                    ins->declaration.dst.reg.type);
            return VKD3D_ERROR;
    }

    return VKD3D_OK;
}

static enum vkd3d_result vsir_program_lower_dcl_output(struct vsir_program *program,
        struct vkd3d_shader_instruction *ins, struct vsir_transformation_context *ctx)
{
    switch (ins->declaration.dst.reg.type)
    {
        case VSIR_REGISTER_INPUT:
        case VSIR_REGISTER_OUTPUT:
        case VSIR_REGISTER_PATCHCONST:
        case VSIR_REGISTER_INCONTROLPOINT:
        case VSIR_REGISTER_OUTCONTROLPOINT:
            break;

        case VSIR_REGISTER_DEPTHOUT:
        case VSIR_REGISTER_SAMPLEMASK:
        case VSIR_REGISTER_DEPTHOUTGE:
        case VSIR_REGISTER_DEPTHOUTLE:
        case VSIR_REGISTER_OUTSTENCILREF:
            bitmap_set(program->io_dcls, ins->declaration.dst.reg.type);
            break;

        default:
            vkd3d_shader_error(ctx->message_context, &ins->location,
                    VKD3D_SHADER_ERROR_VSIR_INVALID_REGISTER_TYPE,
                    "Internal compiler error: invalid register type %#x for DCL_OUTPUT.",
                    ins->declaration.dst.reg.type);
            return VKD3D_ERROR;
    }

    return VKD3D_OK;
}

static enum vkd3d_result vsir_program_lower_d3dbc_modifiers(struct vsir_program *program,
        struct vsir_program_iterator *it, struct vkd3d_shader_message_context *message_context)
{
    struct vkd3d_shader_instruction *ins = vsir_program_iterator_current(it);
    struct vkd3d_shader_instruction *new_ins;
    unsigned int tmp_dst_id, tmp_src_id, i;
    struct vsir_program_iterator new_it;
    float scale;

    for (i = 0; i < ins->src_count; ++i)
    {
        bool bias = false, negate = false, x2 = false;
        struct vsir_src_operand *src = &ins->src[i];

        switch (src->modifiers)
        {
            case VKD3DSPSM_BIASNEG:
                bias = true;
                negate = true;
                break;

            case VKD3DSPSM_BIAS:
                bias = true;
                break;

            case VKD3DSPSM_SIGN:
                bias = true;
                x2 = true;
                break;

            case VKD3DSPSM_SIGNNEG:
                bias = true;
                x2 = true;
                negate = true;
                break;

            case VKD3DSPSM_X2:
                x2 = true;
                break;

            case VKD3DSPSM_X2NEG:
                x2 = true;
                negate = true;
                break;

            case VKD3DSPSM_COMP:
                if (!(new_ins = vsir_program_iterator_insert_before(it, &new_it, 2)))
                    return VKD3D_ERROR_OUT_OF_MEMORY;
                ins = vsir_program_iterator_current(it);

                if (!vsir_instruction_init_with_params(program, new_ins, &ins->location, VSIR_OP_NEG, 1, 1))
                    goto fail;
                new_ins->src[0] = *src;
                new_ins->src[0].modifiers = VKD3DSPSM_NONE;
                tmp_src_id = program->ssa_count++;
                vsir_dst_operand_init_ssa(&new_ins->dst[0], tmp_src_id, src->reg.data_type, src->reg.dimension);

                new_ins = vsir_program_iterator_next(&new_it);
                if (!vsir_instruction_init_with_params(program, new_ins, &ins->location, VSIR_OP_ADD, 1, 2))
                    goto fail;
                vsir_src_operand_init_const_f32(&new_ins->src[0], 1.0f);
                vsir_src_operand_init_ssa(&new_ins->src[1], tmp_src_id, src->reg.data_type, src->reg.dimension);
                tmp_src_id = program->ssa_count++;
                vsir_dst_operand_init_ssa(&new_ins->dst[0], tmp_src_id, src->reg.data_type, src->reg.dimension);

                vsir_src_operand_init_ssa(src, tmp_src_id, src->reg.data_type, src->reg.dimension);
                continue;

            default:
                continue;
        }

        if (!(new_ins = vsir_program_iterator_insert_before(it, &new_it, 1 + bias + x2 + negate)))
            return VKD3D_ERROR_OUT_OF_MEMORY;
        ins = vsir_program_iterator_current(it);

        if (!vsir_instruction_init_with_params(program, new_ins, &ins->location, VSIR_OP_MOV, 1, 1))
            goto fail;
        new_ins->src[0] = *src;
        new_ins->src[0].modifiers = VKD3DSPSM_NONE;
        tmp_src_id = program->ssa_count++;
        vsir_dst_operand_init_ssa(&new_ins->dst[0], tmp_src_id, src->reg.data_type, src->reg.dimension);

        if (bias)
        {
            new_ins = vsir_program_iterator_next(&new_it);
            if (!vsir_instruction_init_with_params(program, new_ins, &ins->location, VSIR_OP_ADD, 1, 2))
                goto fail;
            vsir_src_operand_init_ssa(&new_ins->src[0], tmp_src_id, src->reg.data_type, src->reg.dimension);
            vsir_src_operand_init_const_f32(&new_ins->src[1], -0.5f);
            tmp_src_id = program->ssa_count++;
            vsir_dst_operand_init_ssa(&new_ins->dst[0], tmp_src_id, src->reg.data_type, src->reg.dimension);
        }

        if (x2)
        {
            new_ins = vsir_program_iterator_next(&new_it);
            if (!vsir_instruction_init_with_params(program, new_ins, &ins->location, VSIR_OP_MUL, 1, 2))
                goto fail;
            vsir_src_operand_init_ssa(&new_ins->src[0], tmp_src_id, src->reg.data_type, src->reg.dimension);
            vsir_src_operand_init_const_f32(&new_ins->src[1], 2.0f);
            tmp_src_id = program->ssa_count++;
            vsir_dst_operand_init_ssa(&new_ins->dst[0], tmp_src_id, src->reg.data_type, src->reg.dimension);
        }

        if (negate)
        {
            new_ins = vsir_program_iterator_next(&new_it);
            if (!vsir_instruction_init_with_params(program, new_ins, &ins->location, VSIR_OP_NEG, 1, 1))
                goto fail;
            vsir_src_operand_init_ssa(&new_ins->src[0], tmp_src_id, src->reg.data_type, src->reg.dimension);
            tmp_src_id = program->ssa_count++;
            vsir_dst_operand_init_ssa(&new_ins->dst[0], tmp_src_id, src->reg.data_type, src->reg.dimension);
        }

        vsir_src_operand_init_ssa(src, tmp_src_id, src->reg.data_type, src->reg.dimension);
    }

    for (i = 0; i < ins->dst_count; ++i)
    {
        struct vsir_dst_operand *dst = &ins->dst[i];

        if (!dst->shift)
            continue;

        switch (dst->shift)
        {
            case 1: /* _x2 */
                scale = 2.0f;
                break;
            case 2: /* _x4 */
                scale = 4.0f;
                break;
            case 3: /* _x8 */
                scale = 8.0f;
                break;
            case 13: /* _d8 */
                scale = 0.125f;
                break;
            case 14: /* _d4 */
                scale = 0.25f;
                break;
            case 15: /* _d2 */
                scale = 0.5f;
                break;
            default:
                vkd3d_shader_error(message_context, &ins->location, VKD3D_SHADER_ERROR_VSIR_NOT_IMPLEMENTED,
                        "Unhandled destination shift %#x.", dst->shift);
                return VKD3D_ERROR_NOT_IMPLEMENTED;
        }

        if (!vsir_program_iterator_insert_after(it, 1))
            return VKD3D_ERROR_OUT_OF_MEMORY;
        new_ins = vsir_program_iterator_next(it);
        ins = vsir_program_iterator_prev(it);

        if (!vsir_instruction_init_with_params(program, new_ins, &ins->location, VSIR_OP_MUL, 1, 2))
        {
            vsir_instruction_init(new_ins, &ins->location, VSIR_OP_NOP);
            return VKD3D_ERROR_OUT_OF_MEMORY;
        }

        new_ins->dst[0] = *dst;
        new_ins->dst[0].shift = 0;

        tmp_dst_id = program->ssa_count++;
        vsir_dst_operand_init_ssa(dst, tmp_dst_id, dst->reg.data_type, dst->reg.dimension);
        vsir_src_operand_init_ssa(&new_ins->src[0], tmp_dst_id, dst->reg.data_type, dst->reg.dimension);
        vsir_src_operand_init_const_f32(&new_ins->src[1], scale);
    }

    return VKD3D_OK;

fail:
    vsir_program_iterator_nop_range(&new_it, it, &ins->location);
    return VKD3D_ERROR_OUT_OF_MEMORY;
}

static enum vkd3d_result vsir_program_lower_d3dbc_instructions(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct vkd3d_shader_message_context *message_context = ctx->message_context;
    struct vkd3d_shader_instruction *ins;
    unsigned int tmp_idx = ~0u;

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        enum vkd3d_result ret;

        if ((ret = vsir_program_lower_d3dbc_modifiers(program, &it, message_context)) < 0)
            return ret;
        ins = vsir_program_iterator_current(&it);

        switch (ins->opcode)
        {
            case VSIR_OP_BEM:
                ret = vsir_program_lower_bem(program, &it);
                break;

            case VSIR_OP_BREAKC:
                ret = vsir_program_lower_breakc(program, &it, message_context);
                break;

            case VSIR_OP_DP2ADD:
                ret = vsir_program_lower_dp2add(program, &it);
                break;

            case VSIR_OP_ENDREP:
                ins->opcode = VSIR_OP_ENDLOOP;
                ret = VKD3D_OK;
                break;

            case VSIR_OP_REP:
                ret = vsir_program_lower_rep(program, &it);
                break;

            case VSIR_OP_IFC:
                ret = vsir_program_lower_ifc(program, &it, &tmp_idx, message_context);
                break;

            case VSIR_OP_LRP:
                ret = vsir_program_lower_lrp(program, &it);
                break;

            case VSIR_OP_M3x2:
            case VSIR_OP_M3x3:
            case VSIR_OP_M3x4:
            case VSIR_OP_M4x3:
            case VSIR_OP_M4x4:
                ret = vsir_program_lower_mnxn(program, &it);
                break;

            case VSIR_OP_NRM:
                ret = vsir_program_lower_nrm(program, &it);
                break;

            case VSIR_OP_PHASE:
                vkd3d_shader_instruction_make_nop(ins);
                ret = VKD3D_OK;
                break;

            case VSIR_OP_POW:
                ret = vsir_program_lower_pow(program, &it);
                break;

            case VSIR_OP_SINCOS:
                ret = vsir_program_lower_sm1_sincos(program, &it);
                break;

            case VSIR_OP_SUB:
                ret = vsir_program_lower_sub(program, &it);
                break;

            case VSIR_OP_TEXBEM:
            case VSIR_OP_TEXBEML:
                ret = vsir_program_lower_texbem(program, &it, message_context);
                break;

            case VSIR_OP_TEXCOORD:
                if ((ret = vsir_program_lower_texcoord(program, ins)) < 0)
                    return ret;
                break;

            case VSIR_OP_TEXCRD:
                ret = vsir_program_lower_texcrd(program, ins, message_context);
                break;

            case VSIR_OP_TEXDEPTH:
                ret = vsir_program_lower_texdepth(program, &it, message_context);
                break;

            case VSIR_OP_TEXKILL:
                ret = vsir_program_lower_texkill(program, &it, &tmp_idx);
                break;

            case VSIR_OP_TEX:
            case VSIR_OP_TEXREG2AR:
            case VSIR_OP_TEXREG2GB:
            case VSIR_OP_TEXREG2RGB:
                ret = vsir_program_lower_tex(program, &it, message_context);
                break;

            case VSIR_OP_TEXLD:
                if (program->shader_version.major == 1)
                    ret = vsir_program_lower_texld_sm1(program, ins, message_context);
                else if (ins->flags == VKD3DSI_TEXLD_PROJECT)
                    ret = vsir_program_lower_texldp(program, &it, &tmp_idx);
                else
                    ret = vsir_program_lower_texld(program, ins, message_context);
                break;

            case VSIR_OP_TEXLDD:
                ret = vsir_program_lower_texldd(program, ins);
                break;

            case VSIR_OP_TEXLDL:
                ret = vsir_program_lower_texldl(program, ins);
                break;

            case VSIR_OP_TEXDP3:
            case VSIR_OP_TEXDP3TEX:
            case VSIR_OP_TEXM3x2PAD:
            case VSIR_OP_TEXM3x2TEX:
            case VSIR_OP_TEXM3x3DIFF:
            case VSIR_OP_TEXM3x3PAD:
            case VSIR_OP_TEXM3x3SPEC:
            case VSIR_OP_TEXM3x3TEX:
            case VSIR_OP_TEXM3x3VSPEC:
                vkd3d_shader_error(ctx->message_context, &ins->location, VKD3D_SHADER_ERROR_VSIR_NOT_IMPLEMENTED,
                        "Aborting due to unimplemented feature: Combined sampler instruction \"%s\" (%#x).",
                        vsir_opcode_get_name(ins->opcode, "<unknown>"), ins->opcode);
                return VKD3D_ERROR_NOT_IMPLEMENTED;

            default:
                ret = VKD3D_OK;
                break;
        }

        if (ret < 0)
            return ret;
    }

    return VKD3D_OK;
}

static struct vkd3d_shader_instruction *vsir_program_iterator_dcl_indexable_temp_before(
        struct vsir_transformation_context *ctx, struct vsir_program_iterator *it, size_t idx, size_t register_size)
{
    struct vkd3d_shader_location loc = ctx->null_location;
    struct vkd3d_shader_indexable_temp *t;
    struct vkd3d_shader_instruction *ins;

    if ((ins = vsir_program_iterator_current(it)))
        loc = ins->location;

    if (!(ins = vsir_program_iterator_insert_before_and_move(it, 1)))
        return NULL;

    vsir_instruction_init(ins, &loc, VSIR_OP_DCL_INDEXABLE_TEMP);
    t = &ins->declaration.indexable_temp;
    t->register_idx = idx;
    t->register_size = register_size;
    t->alignment = 0;
    t->data_type = VSIR_DATA_F32;
    t->component_count = 4;
    t->has_function_scope = false;

    vsir_program_iterator_next(it);

    return ins;
}

static enum vkd3d_result vsir_program_copy_d3dbc_input_to_indexable_temp(struct vsir_program *program,
        struct vsir_transformation_context *ctx, unsigned int *idxtemp_idx)
{
    struct vsir_program_iterator mov_it = vsir_program_iterator(&program->instructions);
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct vkd3d_shader_location loc = ctx->null_location;
    struct vkd3d_shader_instruction *ins;
    size_t register_size = 0;

    *idxtemp_idx = vsir_program_get_idxtemp_count(program);

    for (unsigned int i = 0; i < program->input_signature.element_count; ++i)
    {
        const struct vsir_signature_element *e = &program->input_signature.elements[i];

        register_size = max(register_size, e->register_index + 1);
    }

    if (!register_size)
        return VKD3D_OK;

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        if (!vsir_instruction_is_dcl(ins) && ins->opcode != VSIR_OP_NOP)
        {
            loc = ins->location;
            break;
        }
    }

    if (!vsir_program_iterator_dcl_indexable_temp_before(ctx, &it, *idxtemp_idx, register_size))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    if (!(ins = vsir_program_iterator_insert_before(&it, &mov_it, program->input_signature.element_count)))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    for (unsigned int i = 0; i < program->input_signature.element_count; ++i)
    {
        const struct vsir_signature_element *e = &program->input_signature.elements[i];
        struct vsir_dst_operand *dst;
        struct vsir_src_operand *src;

        if (!vsir_instruction_init_with_params(program, ins, &loc, VSIR_OP_MOV, 1, 1))
            goto fail;

        dst = &ins->dst[0];
        vsir_dst_operand_init(dst, VSIR_REGISTER_IDXTEMP, VSIR_DATA_F32, 2);
        dst->reg.idx[0].offset = *idxtemp_idx;
        dst->reg.idx[1].offset = e->register_index;
        dst->reg.dimension = VSIR_DIMENSION_VEC4;
        dst->write_mask = e->mask;

        src = &ins->src[0];
        vsir_src_operand_init(src, VSIR_REGISTER_INPUT, VSIR_DATA_F32, 1);
        src->reg.idx[0].offset = e->register_index;
        src->reg.dimension = VSIR_DIMENSION_VEC4;
        src->modifiers = 0;
        src->swizzle = vsir_swizzle_from_writemask(e->mask);

        ins = vsir_program_iterator_next(&mov_it);
    }
    return VKD3D_OK;

fail:
    vsir_program_iterator_prev(&it);
    vsir_program_iterator_nop_range(&mov_it, &it, &loc);
    return VKD3D_ERROR_OUT_OF_MEMORY;
}

static bool is_input_register_with_loop_relative_addressing(struct vsir_operand *operand)
{
    if (operand->type != VSIR_REGISTER_INPUT)
        return false;
    if (!operand->idx_count || !operand->idx[0].rel_addr)
        return false;
    return operand->idx[0].rel_addr->reg.type == VSIR_REGISTER_LOOP;
}

static enum vkd3d_result vsir_program_lower_d3dbc_loops(
        struct vsir_program *program, struct vsir_transformation_context *ctx)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    bool has_loop = false, has_input_with_loop_rel_addr = false;
    struct vkd3d_shader_instruction *ins;
    unsigned int idxtemp_idx = 0, i;
    enum vkd3d_result ret;

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        if (ins->opcode == VSIR_OP_LOOP)
            has_loop = true;

        if (!vsir_instruction_is_dcl(ins))
        {
            for (i = 0; i < ins->dst_count; ++i)
            {
                has_input_with_loop_rel_addr |= is_input_register_with_loop_relative_addressing(&ins->dst[i].reg);
            }
            for (i = 0; i < ins->src_count; ++i)
            {
                has_input_with_loop_rel_addr |= is_input_register_with_loop_relative_addressing(&ins->src[i].reg);
            }
            if (has_input_with_loop_rel_addr)
                break;
        }
    }
    if (!has_loop)
        return VKD3D_OK;
    if (has_input_with_loop_rel_addr)
        vsir_program_copy_d3dbc_input_to_indexable_temp(program, ctx, &idxtemp_idx);

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        if (ins->opcode == VSIR_OP_LOOP)
        {
            if ((ret = vsir_program_lower_loop(program, &it, idxtemp_idx)) < 0)
                return ret;
        }
    }
    return VKD3D_OK;
}

static enum vkd3d_result vsir_program_lower_modifiers(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions), new_it;
    struct vkd3d_shader_instruction *ins, *new_ins;
    enum vkd3d_result ret = VKD3D_OK;
    unsigned int i, j;

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        for (i = 0; i < ins->src_count; ++i)
        {
            enum vkd3d_shader_opcode new_opcodes[2] = {VSIR_OP_NOP, VSIR_OP_NOP};
            struct vsir_src_operand *src = &ins->src[i];

            switch (src->modifiers)
            {
                case VKD3DSPSM_NONE:
                    continue;

                case VKD3DSPSM_ABS:
                    new_opcodes[0] = VSIR_OP_ABS;
                    break;

                case VKD3DSPSM_NEG:
                    new_opcodes[0] = data_type_is_integer(src->reg.data_type) ? VSIR_OP_INEG : VSIR_OP_NEG;
                    break;

                case VKD3DSPSM_ABSNEG:
                    new_opcodes[0] = VSIR_OP_ABS;
                    new_opcodes[1] = VSIR_OP_NEG;
                    break;

                case VKD3DSPSM_DW:
                case VKD3DSPSM_DZ:
                    if (!(new_ins = vsir_program_iterator_insert_before(&it, &new_it, 1)))
                        return VKD3D_ERROR_OUT_OF_MEMORY;
                    ins = vsir_program_iterator_current(&it);

                    if (!vsir_instruction_init_with_params(program, new_ins, &ins->location, VSIR_OP_DIV, 1, 2))
                    {
                        vkd3d_shader_instruction_make_nop(new_ins);
                        return VKD3D_ERROR_OUT_OF_MEMORY;
                    }

                    vsir_dst_operand_init_ssa_f32v4(&new_ins->dst[0], program->ssa_count);
                    new_ins->src[0] = *src;
                    new_ins->src[0].swizzle = VKD3D_SHADER_NO_SWIZZLE;
                    new_ins->src[0].modifiers = VKD3DSPSM_NONE;
                    new_ins->src[1] = new_ins->src[0];
                    if (!vsir_operand_clone_indirect_indices(&new_ins->src[1].reg, program))
                    {
                        vkd3d_shader_instruction_make_nop(new_ins);
                        return VKD3D_ERROR_OUT_OF_MEMORY;
                    }
                    if (src->modifiers == VKD3DSPSM_DW)
                        new_ins->src[1].swizzle = VKD3D_SHADER_SWIZZLE(W, W, W, W);
                    else
                        new_ins->src[1].swizzle = VKD3D_SHADER_SWIZZLE(Z, Z, Z, Z);

                    vsir_src_operand_init_ssa_f32v4(src, program->ssa_count);

                    ++program->ssa_count;
                    continue;

                default:
                    vkd3d_shader_error(ctx->message_context, &ins->location, VKD3D_SHADER_ERROR_VSIR_NOT_IMPLEMENTED,
                            "Aborting due to unimplemented feature: Source modifier %#x.", src->modifiers);
                    ret = VKD3D_ERROR_NOT_IMPLEMENTED;
                    continue;
            }

            for (j = 0; j < 2 && new_opcodes[j] != VSIR_OP_NOP; ++j)
            {
                if (!(new_ins = vsir_program_iterator_insert_before(&it, &new_it, 1)))
                    return VKD3D_ERROR_OUT_OF_MEMORY;
                ins = vsir_program_iterator_current(&it);

                if (!vsir_instruction_init_with_params(program, new_ins, &ins->location, new_opcodes[j], 1, 1))
                {
                    vkd3d_shader_instruction_make_nop(new_ins);
                    return VKD3D_ERROR_OUT_OF_MEMORY;
                }

                new_ins->src[0] = *src;
                new_ins->src[0].modifiers = VKD3DSPSM_NONE;

                vsir_dst_operand_init_ssa(&new_ins->dst[0], program->ssa_count,
                        src->reg.data_type, src->reg.dimension);
                vsir_src_operand_init_ssa(src, program->ssa_count, src->reg.data_type, src->reg.dimension);

                if (data_type_is_64_bit(src->reg.data_type))
                {
                    new_ins->dst[0].write_mask = vsir_write_mask_64_from_32(new_ins->dst[0].write_mask);
                    src->swizzle = vsir_swizzle_64_from_32(src->swizzle);
                }

                ++program->ssa_count;
            }
        }

        for (i = 0; i < ins->dst_count; ++i)
        {
            struct vsir_dst_operand *dst = &ins->dst[i];

            /* It is always legitimate to ignore _pp. */
            dst->modifiers &= ~VKD3DSPDM_PARTIALPRECISION;

            if (dst->modifiers & ~VKD3DSPDM_SATURATE)
            {
                vkd3d_shader_error(ctx->message_context, &ins->location, VKD3D_SHADER_ERROR_VSIR_NOT_IMPLEMENTED,
                        "Aborting due to unimplemented feature: Destination modifier %#x.", dst->modifiers);
                ret = VKD3D_ERROR_NOT_IMPLEMENTED;
                continue;
            }

            if (dst->modifiers & VKD3DSPDM_SATURATE)
            {
                if (!vsir_program_iterator_insert_after(&it, 1))
                    return VKD3D_ERROR_OUT_OF_MEMORY;
                new_ins = vsir_program_iterator_next(&it);
                ins = vsir_program_iterator_prev(&it);

                if (!vsir_instruction_init_with_params(program, new_ins, &ins->location, VSIR_OP_SATURATE, 1, 1))
                {
                    vkd3d_shader_instruction_make_nop(new_ins);
                    return VKD3D_ERROR_OUT_OF_MEMORY;
                }

                new_ins->dst[0] = *dst;
                new_ins->dst[0].modifiers &= ~VKD3DSPDM_SATURATE;

                vsir_dst_operand_init_ssa(dst, program->ssa_count, dst->reg.data_type, dst->reg.dimension);
                vsir_src_operand_init_ssa(&new_ins->src[0], program->ssa_count,
                        dst->reg.data_type, dst->reg.dimension);

                if (data_type_is_64_bit(dst->reg.data_type))
                {
                    dst->write_mask = vsir_write_mask_64_from_32(dst->write_mask);
                    new_ins->src[0].swizzle = vsir_swizzle_64_from_32(new_ins->src[0].swizzle);
                }

                ++program->ssa_count;
            }
        }
    }

    program->normalisation_flags.has_no_modifiers = true;

    return ret;
}

static enum vkd3d_result vsir_program_lower_instructions(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct vkd3d_shader_instruction *ins;
    enum vkd3d_result ret;

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        switch (ins->opcode)
        {
            case VSIR_OP_MAD:
                if ((ret = vsir_program_lower_precise_mad(program, &it)) < 0)
                    return ret;
                break;

            case VSIR_OP_DCL:
            case VSIR_OP_DCL_CONSTANT_BUFFER:
            case VSIR_OP_DCL_GLOBAL_FLAGS:
            case VSIR_OP_DCL_IMMEDIATE_CONSTANT_BUFFER:
            case VSIR_OP_DCL_INPUT_CONTROL_POINT_COUNT:
            case VSIR_OP_DCL_INPUT_PRIMITIVE:
            case VSIR_OP_DCL_OUTPUT_CONTROL_POINT_COUNT:
            case VSIR_OP_DCL_OUTPUT_TOPOLOGY:
            case VSIR_OP_DCL_RESOURCE_RAW:
            case VSIR_OP_DCL_RESOURCE_STRUCTURED:
            case VSIR_OP_DCL_SAMPLER:
            case VSIR_OP_DCL_TEMPS:
            case VSIR_OP_DCL_TESSELLATOR_DOMAIN:
            case VSIR_OP_DCL_TESSELLATOR_OUTPUT_PRIMITIVE:
            case VSIR_OP_DCL_TESSELLATOR_PARTITIONING:
            case VSIR_OP_DCL_TGSM_RAW:
            case VSIR_OP_DCL_TGSM_STRUCTURED:
            case VSIR_OP_DCL_THREAD_GROUP:
            case VSIR_OP_DCL_UAV_RAW:
            case VSIR_OP_DCL_UAV_STRUCTURED:
            case VSIR_OP_DCL_UAV_TYPED:
            case VSIR_OP_DCL_VERTICES_OUT:
                vkd3d_shader_instruction_make_nop(ins);
                break;

            case VSIR_OP_DCL_INPUT:
                vsir_program_lower_dcl_input(program, ins, ctx);
                vkd3d_shader_instruction_make_nop(ins);
                break;

            case VSIR_OP_DCL_OUTPUT:
                vsir_program_lower_dcl_output(program, ins, ctx);
                vkd3d_shader_instruction_make_nop(ins);
                break;

            case VSIR_OP_DCL_INPUT_SGV:
            case VSIR_OP_DCL_INPUT_SIV:
            case VSIR_OP_DCL_INPUT_PS:
            case VSIR_OP_DCL_INPUT_PS_SGV:
            case VSIR_OP_DCL_INPUT_PS_SIV:
            case VSIR_OP_DCL_OUTPUT_SGV:
            case VSIR_OP_DCL_OUTPUT_SIV:
                vkd3d_shader_instruction_make_nop(ins);
                break;

            case VSIR_OP_FIRSTBIT_HI:
            case VSIR_OP_FIRSTBIT_SHI:
                if (!ctx->target_has_clz)
                {
                    if ((ret = vsir_program_lower_clz(program, &it, ctx)) < 0)
                        return ret;
                }
                else if (ins->opcode == VSIR_OP_FIRSTBIT_SHI)
                {
                    if ((ret = vsir_program_lower_signed_clz(program, &it, ctx)) < 0)
                        return ret;
                }
                break;

            case VSIR_OP_IMUL:
            case VSIR_OP_UMUL:
                if ((ret = vsir_program_lower_imul(program, ins, ctx)) < 0)
                    return ret;
                break;

            case VSIR_OP_UDIV:
                if ((ret = vsir_program_lower_udiv(program, &it, ctx)) < 0)
                    return ret;
                break;

            case VSIR_OP_SINCOS:
                if ((ret = vsir_program_lower_sm4_sincos(program, &it, ctx)) < 0)
                    return ret;
                break;

            case VSIR_OP_SWAPC:
                if ((ret = vsir_program_lower_swapc(program, &it, ctx)) < 0)
                    return ret;
                break;

            default:
                break;
        }
    }

    return VKD3D_OK;
}

/* 1.0-1.3 pixel shaders allow writing t# registers, at which point they
 * effectively behave like normal r# temps. Convert them to r# registers.
 * t# registers which are read before being written contain TEXCOORD varyings,
 * just as in 1.4 and 2.x, and will later be lowered to v# registers.
 *
 * Registers which are partially written are rejected by the native validator,
 * but with a "read of uninitialized component" message that suggests that once
 * any component of a t# register is written, none of the components contain
 * texcoord data. */
static enum vkd3d_result vsir_program_lower_texture_writes(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct vkd3d_shader_instruction *ins;
    unsigned int texture_temp_idx = ~0u;
    uint32_t texture_written_mask = 0;

    /* We run before I/O normalization. */
    VKD3D_ASSERT(program->normalisation_level < VSIR_NORMALISED_SM6);

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        for (unsigned int i = 0; i < ins->src_count; ++i)
        {
            struct vsir_src_operand *src = &ins->src[i];

            if (src->reg.type == VSIR_REGISTER_TEXTURE
                    && bitmap_is_set(&texture_written_mask, src->reg.idx[0].offset))
            {
                src->reg.type = VSIR_REGISTER_TEMP;
                src->reg.idx[0].offset += texture_temp_idx;
            }
        }

        for (unsigned int i = 0; i < ins->dst_count; ++i)
        {
            struct vsir_dst_operand *dst = &ins->dst[i];

            if (dst->reg.type == VSIR_REGISTER_TEXTURE)
            {
                bitmap_set(&texture_written_mask, dst->reg.idx[0].offset);
                if (texture_temp_idx == ~0u)
                {
                    texture_temp_idx = program->temp_count;
                    /* These versions have 4 texture registers. */
                    program->temp_count += 4;
                }
                dst->reg.type = VSIR_REGISTER_TEMP;
                dst->reg.idx[0].offset += texture_temp_idx;
            }
        }
    }

    return VKD3D_OK;
}

/* Ensure that the program closes with a ret. sm1 programs do not, by default.
 * Many of our IR passes rely on this in order to insert instructions at the
 * end of execution. */
static enum vkd3d_result vsir_program_ensure_ret(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct vkd3d_shader_instruction *ins;
    struct vkd3d_shader_location loc;

    if (!(ins = vsir_program_iterator_tail(&it)))
        loc = ctx->null_location;
    else if (ins->opcode == VSIR_OP_RET)
        return VKD3D_OK;
    else
        loc = ins->location;

    if (!(ins = vsir_program_append(program)))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    vsir_instruction_init(ins, &loc, VSIR_OP_RET);

    return VKD3D_OK;
}

/* ps_1_* outputs color in r0. Add an instruction to copy that to oC0.
 * We don't need to modify the signature since it already contains COLOR. */
static enum vkd3d_result vsir_program_normalise_ps1_output(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct vkd3d_shader_instruction *ins;
    struct vkd3d_shader_location loc;

    /* Note we run before I/O normalization. */
    VKD3D_ASSERT(program->normalisation_level == VSIR_NORMALISED_SM4);

    if (!(ins = vsir_program_iterator_tail(&it)))
        return VKD3D_OK;
    loc = ins->location;

    if (!(ins = vsir_program_append(program)))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    if (!vsir_instruction_init_with_params(program, ins, &loc, VSIR_OP_SATURATE, 1, 1))
    {
        vsir_instruction_init(ins, &loc, VSIR_OP_NOP);
        return VKD3D_ERROR_OUT_OF_MEMORY;
    }

    vsir_src_operand_init_temp_f32v4(&ins->src[0], 0);
    ins->src[0].swizzle = VKD3D_SHADER_NO_SWIZZLE;
    vsir_dst_operand_init(&ins->dst[0], VSIR_REGISTER_COLOROUT, VSIR_DATA_F32, 1);
    ins->dst[0].reg.idx[0].offset = 0;
    ins->dst[0].reg.dimension = VSIR_DIMENSION_VEC4;
    ins->dst[0].write_mask = VKD3DSP_WRITEMASK_ALL;

    return VKD3D_OK;
}

/* In vs_3_0, the point size output is a normal output register declared with dcl_psize.
 * Remap writes to that register to the point size system value register. */
static enum vkd3d_result vsir_program_normalise_vs3_point_size_output(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    const struct vsir_signature_element *e;
    struct vkd3d_shader_instruction *ins;

    if (!program->has_point_size)
        return VKD3D_OK;

    e = vsir_signature_find_element_by_name(&program->output_signature, "PSIZE", 0);
    VKD3D_ASSERT(e);

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        if (vsir_instruction_is_dcl(ins))
            continue;

        for (size_t j = 0; j < ins->dst_count; ++j)
        {
            struct vsir_operand *reg = &ins->dst[j].reg;

            /* Remap the PSIZE output register to the point size sysval register. */
            if (reg->type == VSIR_REGISTER_OUTPUT && reg->idx[0].offset == e->register_index)
            {
                reg->type = VSIR_REGISTER_OUT_POINT_SIZE;
                reg->idx_count = 0;
            }
        }
    }

    return VKD3D_OK;
}

static enum vkd3d_result vsir_program_clamp_vs2_color_output(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct vkd3d_shader_instruction *ins;

    if (program->shader_version.type != VKD3D_SHADER_TYPE_VERTEX)
        return VKD3D_OK;

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        if (vsir_instruction_is_dcl(ins))
            continue;

        for (size_t j = 0; j < ins->dst_count; ++j)
        {
            struct vsir_operand *operand = &ins->dst[j].reg;

            if (operand->type == VSIR_REGISTER_ATTROUT)
                ins->dst[j].modifiers |= VKD3DSPDM_SATURATE;
        }
    }

    return VKD3D_OK;
}

static struct vsir_signature_element *add_signature_element(struct vsir_signature *signature,
        const char *semantic_name, uint32_t semantic_index, uint32_t mask, uint32_t register_index,
        enum vkd3d_shader_interpolation_mode interpolation_mode)
{
    struct vsir_signature_element *new_elements, *e;

    if (!(new_elements = vkd3d_realloc(signature->elements,
            (signature->element_count + 1) * sizeof(*signature->elements))))
        return NULL;
    signature->elements = new_elements;
    e = &signature->elements[signature->element_count++];
    memset(e, 0, sizeof(*e));
    e->semantic_name = vkd3d_strdup(semantic_name);
    e->semantic_index = semantic_index;
    e->sysval_semantic = VKD3D_SHADER_SV_NONE;
    e->component_type = VKD3D_SHADER_COMPONENT_FLOAT;
    e->register_count = 1;
    e->mask = mask;
    e->used_mask = mask;
    e->register_index = register_index;
    e->target_location = register_index;
    e->interpolation_mode = interpolation_mode;
    return e;
}

static enum vkd3d_result vsir_program_add_diffuse_output(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    struct vsir_signature *signature = &program->output_signature;
    struct vsir_signature_element *e;

    if (program->shader_version.type != VKD3D_SHADER_TYPE_VERTEX)
        return VKD3D_OK;

    if ((e = vsir_signature_find_element_by_name(signature, "COLOR", 0)))
    {
        program->diffuse_written_mask = e->mask;
        e->mask = VKD3DSP_WRITEMASK_ALL;

        return VKD3D_OK;
    }

    if (!add_signature_element(signature, "COLOR", 0, VKD3DSP_WRITEMASK_ALL, SM1_COLOR_REGISTER_OFFSET, VKD3DSIM_NONE))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    return VKD3D_OK;
}

/* Uninitialized components of diffuse yield 1.0 in SM1-2. Implement this by
 * always writing diffuse in those versions, even if the PS doesn't read it. */
static enum vkd3d_result vsir_program_ensure_diffuse(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct vkd3d_shader_location loc = ctx->null_location;
    struct vkd3d_shader_instruction *ins;
    unsigned int i;

    if (program->shader_version.type != VKD3D_SHADER_TYPE_VERTEX
            || program->diffuse_written_mask == VKD3DSP_WRITEMASK_ALL)
        return VKD3D_OK;

    /* Write the instruction after all LABEL, DCL, and NOP instructions.
     * We need to skip NOP instructions because they might result from removed
     * DCLs, and there could still be DCLs after NOPs. */
    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        if (!vsir_instruction_is_dcl(ins) && ins->opcode != VSIR_OP_LABEL && ins->opcode != VSIR_OP_NOP)
        {
            loc = ins->location;
            break;
        }
    }

    if (!(ins = vsir_program_iterator_insert_before_and_move(&it, 1)))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    vsir_instruction_init_with_params(program, ins, &loc, VSIR_OP_MOV, 1, 1);
    vsir_dst_operand_init(&ins->dst[0], VSIR_REGISTER_ATTROUT, VSIR_DATA_F32, 1);
    ins->dst[0].reg.idx[0].offset = 0;
    ins->dst[0].reg.dimension = VSIR_DIMENSION_VEC4;
    ins->dst[0].write_mask = VKD3DSP_WRITEMASK_ALL & ~program->diffuse_written_mask;
    vsir_src_operand_init(&ins->src[0], VSIR_REGISTER_IMMCONST, VSIR_DATA_F32, 0);
    ins->src[0].reg.dimension = VSIR_DIMENSION_VEC4;
    ins->src[0].swizzle = VKD3D_SHADER_NO_SWIZZLE;
    for (i = 0; i < 4; ++i)
        ins->src[0].reg.u.immconst_f32[i] = 1.0f;
    return VKD3D_OK;
}

static const struct vkd3d_shader_varying_map *find_varying_map(
        const struct vkd3d_shader_varying_map_info *varying_map, unsigned int signature_idx)
{
    unsigned int i;

    for (i = 0; i < varying_map->varying_count; ++i)
    {
        if (varying_map->varying_map[i].output_signature_index == signature_idx)
            return &varying_map->varying_map[i];
    }

    return NULL;
}

static bool target_allows_subset_masks(const struct vkd3d_shader_compile_info *info)
{
    const struct vkd3d_shader_spirv_target_info *spirv_info;
    enum vkd3d_shader_spirv_environment environment;

    switch (info->target_type)
    {
        case VKD3D_SHADER_TARGET_SPIRV_BINARY:
            spirv_info = vkd3d_find_struct(info->next, SPIRV_TARGET_INFO);
            environment = spirv_info ? spirv_info->environment : VKD3D_SHADER_SPIRV_ENVIRONMENT_VULKAN_1_0;

            switch (environment)
            {
                case VKD3D_SHADER_SPIRV_ENVIRONMENT_OPENGL_4_5:
                    return true;

                case VKD3D_SHADER_SPIRV_ENVIRONMENT_VULKAN_1_0:
                case VKD3D_SHADER_SPIRV_ENVIRONMENT_VULKAN_1_1:
                    /* FIXME: Allow KHR_maintenance4. */
                    return false;

                default:
                    FIXME("Unrecognized environment %#x.\n", environment);
                    return false;
            }

        default:
            return true;
    }
}

static void remove_unread_output_components(const struct vsir_signature *signature,
        struct vkd3d_shader_instruction *ins, struct vsir_dst_operand *dst)
{
    const struct vsir_signature_element *e;

    switch (dst->reg.type)
    {
        case VSIR_REGISTER_OUTPUT:
        case VSIR_REGISTER_TEXCRDOUT:
            e = vsir_signature_find_element_for_reg(signature, dst->reg.idx[0].offset, 0);
            break;

        case VSIR_REGISTER_ATTROUT:
            e = vsir_signature_find_element_for_reg(signature,
                    SM1_COLOR_REGISTER_OFFSET + dst->reg.idx[0].offset, 0);
            break;

        case VSIR_REGISTER_RASTOUT:
            e = vsir_signature_find_element_for_reg(signature,
                    SM1_RASTOUT_REGISTER_OFFSET + dst->reg.idx[0].offset, 0);
            break;

        default:
            return;
    }

    /* We already changed the mask earlier. */
    dst->write_mask &= e->mask;

    if (!dst->write_mask)
    {
        if (ins->dst_count == 1)
            vkd3d_shader_instruction_make_nop(ins);
        else
            vsir_dst_operand_init_null(dst);
    }
}

static enum vkd3d_result vsir_program_remap_output_signature(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    const struct vkd3d_shader_compile_info *compile_info = ctx->compile_info;
    bool allows_subset_masks = target_allows_subset_masks(compile_info);
    struct vsir_signature *signature = &program->output_signature;
    unsigned int orig_element_count = signature->element_count;
    const struct vkd3d_shader_varying_map_info *varying_map;
    struct vsir_signature_element *new_elements, *e;
    unsigned int uninit_varying_count = 0;
    unsigned int subset_varying_count = 0;
    struct vkd3d_shader_instruction *ins;
    unsigned int new_register_count = 0;
    unsigned int partial = 0;
    unsigned int i;

    if (!(varying_map = vkd3d_find_struct(compile_info->next, VARYING_MAP_INFO)))
        return VKD3D_OK;

    for (i = 0; i < signature->element_count; ++i)
    {
        const struct vkd3d_shader_varying_map *map = find_varying_map(varying_map, i);

        e = &signature->elements[i];
        if (map)
        {
            unsigned int input_mask = map->input_mask;

            e->target_location = map->input_register_index;

            TRACE("Mapping signature index %u (mask %#x) to target location %u (mask %#x).\n",
                    i, e->mask, map->input_register_index, map->input_mask);

            ++subset_varying_count;
            if (input_mask & ~e->mask)
            {
                ++partial;
            }
            else if (!allows_subset_masks)
            {
                e->mask = input_mask;
                e->used_mask &= input_mask;
            }
        }
        else
        {
            TRACE("Marking signature index %u (mask %#x) as unused.\n", i, e->mask);

            e->target_location = SIGNATURE_TARGET_LOCATION_UNUSED;
        }

        new_register_count = max(new_register_count, e->register_index + 1);
    }

    /* Handle uninitialized varyings by writing them before every ret.
     *
     * As far as sm1-sm3 is concerned, drivers disagree on what uninitialized
     * varyings contain.
     *
     * - Diffuse (COLOR0) reliably contains (1, 1, 1, 1) in SM1/2.
     *   In SM3 it may contain (0, 0, 0, 0), (0, 0, 0, 1), or (1, 1, 1, 1).
     *
     * - Specular (COLOR1) contains (0, 0, 0, 0) or (0, 0, 0, 1).
     *   WARP writes (1, 1, 1, 1).
     *
     * - Anything else contains (0, 0, 0, 0) or (0, 0, 0, 1).
     *
     * We don't have enough knowledge to identify diffuse here. Instead we deal
     * with that in vsir_program_ensure_diffuse(), by always writing diffuse if
     * the shader doesn't.
     */

    for (i = 0; i < varying_map->varying_count; ++i)
    {
        if (varying_map->varying_map[i].output_signature_index >= signature->element_count)
            ++uninit_varying_count;
    }

    if (!(new_elements = vkd3d_realloc(signature->elements,
            (signature->element_count + uninit_varying_count) * sizeof(*signature->elements))))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    signature->elements = new_elements;

    for (i = 0; i < varying_map->varying_count; ++i)
    {
        const struct vkd3d_shader_varying_map *map = &varying_map->varying_map[i];

        if (map->output_signature_index < orig_element_count)
            continue;

        TRACE("Synthesizing zero value for uninitialized output %u (mask %u).\n",
                map->input_register_index, map->input_mask);
        e = &signature->elements[signature->element_count++];
        memset(e, 0, sizeof(*e));
        if (!(e->semantic_name = vkd3d_strdup("$unused")))
            return VKD3D_ERROR_OUT_OF_MEMORY;
        e->sysval_semantic = VKD3D_SHADER_SV_NONE;
        e->component_type = VKD3D_SHADER_COMPONENT_FLOAT;
        e->register_count = 1;
        e->mask = map->input_mask;
        e->used_mask = map->input_mask;
        e->register_index = new_register_count++;
        e->target_location = map->input_register_index;
        e->interpolation_mode = VKD3DSIM_LINEAR;
    }

    /* Write each uninitialized varying before each ret. */
    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        const struct vkd3d_shader_varying_map *map;
        struct vkd3d_shader_location loc;
        unsigned int init_mask;

        if (ins->opcode != VSIR_OP_RET)
            continue;

        loc = ins->location;
        if (!(ins = vsir_program_iterator_insert_before_and_move(&it, uninit_varying_count + partial)))
            return VKD3D_ERROR_OUT_OF_MEMORY;

        for (i = 0; i < signature->element_count; ++i)
        {
            e = &signature->elements[i];

            if (i < signature->element_count - uninit_varying_count)
            {
                if (!(map = find_varying_map(varying_map, i)))
                    continue;

                if (!(init_mask = map->input_mask & ~e->mask))
                    continue;

                if (!allows_subset_masks)
                {
                    e->mask = map->input_mask;
                    e->used_mask &= map->input_mask;
                }
                e->mask |= init_mask;
                e->used_mask |= init_mask;
            }
            else
            {
                init_mask = e->mask;
            }

            vsir_instruction_init_with_params(program, ins, &loc, VSIR_OP_MOV, 1, 1);
            vsir_dst_operand_init_output(&ins->dst[0], VSIR_DATA_F32, e->register_index, init_mask);
            vsir_src_operand_init(&ins->src[0], VSIR_REGISTER_IMMCONST, VSIR_DATA_F32, 0);
            ins->src[0].reg.dimension = VSIR_DIMENSION_VEC4;
            ins->src[0].swizzle = VKD3D_SHADER_NO_SWIZZLE;
            ins = vsir_program_iterator_next(&it);
        }
    }

    /* Vulkan (without KHR_maintenance4) disallows any mismatching masks,
     * including when the input mask is a proper subset of the output mask.
     * Resolve this by rewriting the shader to remove unread components from
     * any writes to the output variable. */

    if (!subset_varying_count || allows_subset_masks)
        return VKD3D_OK;

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        for (unsigned int j = 0; j < ins->dst_count; ++j)
            remove_unread_output_components(signature, ins, &ins->dst[j]);
    }

    return VKD3D_OK;
}

struct hull_flattener
{
    struct vsir_program *program;

    enum vkd3d_shader_opcode phase;
    struct vkd3d_shader_location last_ret_location;
    unsigned int *ssa_map;
    unsigned int orig_ssa_count;
};

static void flattener_fixup_ssa_register(struct hull_flattener *normaliser,
        struct vsir_operand *reg, unsigned int instance_id)
{
    unsigned int id;

    if (!vsir_operand_is_ssa(reg))
        return;

    /* No need to alter the first copy, they are already not conflicting. */
    if (instance_id == 0)
        return;

    id = reg->idx[0].offset;
    VKD3D_ASSERT(id < normaliser->orig_ssa_count);
    if (normaliser->ssa_map[id] == UINT_MAX)
        normaliser->ssa_map[id] = normaliser->program->ssa_count++;
    reg->idx[0].offset = normaliser->ssa_map[id];
}

static void flattener_fixup_register_indices(struct hull_flattener *normaliser,
        struct vsir_operand *reg, unsigned int instance_id)
{
    unsigned int i;

    flattener_fixup_ssa_register(normaliser, reg, instance_id);

    for (i = 0; i < reg->idx_count; ++i)
    {
        if (reg->idx[i].rel_addr)
        {
            flattener_fixup_ssa_register(normaliser, &reg->idx[i].rel_addr->reg, instance_id);
            if (vsir_operand_is_phase_instance_id(&reg->idx[i].rel_addr->reg))
            {
                reg->idx[i].rel_addr = NULL;
                reg->idx[i].offset += instance_id;
            }
        }
    }
}

static void flattener_fixup_registers(struct hull_flattener *normaliser,
        struct vkd3d_shader_instruction *ins, unsigned int instance_id)
{
    struct vsir_operand *reg;
    unsigned int i;

    for (i = 0; i < ins->src_count; ++i)
    {
        reg = &ins->src[i].reg;
        if (vsir_operand_is_phase_instance_id(reg))
        {
            vsir_operand_init(reg, VSIR_REGISTER_IMMCONST, reg->data_type, 0);
            reg->u.immconst_u32[0] = instance_id;
            continue;
        }
        flattener_fixup_register_indices(normaliser, reg, instance_id);
    }

    for (i = 0; i < ins->dst_count; ++i)
        flattener_fixup_register_indices(normaliser, &ins->dst[i].reg, instance_id);
}

static enum vkd3d_result flattener_replicate_location(struct hull_flattener *normaliser,
        struct vsir_program_iterator *it, size_t instance_count, size_t instruction_count)
{
    struct vsir_program_iterator dst_it, src_it, first_it;
    struct vkd3d_shader_instruction *ins, *src_ins;
    unsigned int i, j;
    size_t count;

    VKD3D_ASSERT(instance_count);
    count = (instance_count - 1) * instruction_count;
    if (!vsir_program_iterator_insert_before(it, &first_it, count))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    /* Make a copy of the non-dcl instructions for each instance. */
    dst_it = first_it;
    for (i = 1; i < instance_count; ++i)
    {
        src_it = *it;
        for (j = 0; j < instruction_count; ++j)
        {
            src_ins = vsir_program_iterator_current(&src_it);
            if (!vsir_program_iterator_clone_instruction(normaliser->program, &dst_it, src_ins))
                return VKD3D_ERROR_OUT_OF_MEMORY;

            vsir_program_iterator_next(&dst_it);
            vsir_program_iterator_next(&src_it);
        }
    }
    /* Replace each reference to the instance id with a constant instance id. */
    *it = first_it;
    for (i = 0; i < instance_count; ++i)
    {
        if (i)
            memset(normaliser->ssa_map, 0xff, normaliser->orig_ssa_count * sizeof(*normaliser->ssa_map));

        for (j = 0; j < instruction_count; ++j)
        {
            ins = vsir_program_iterator_current(it);
            flattener_fixup_registers(normaliser, ins, i);
            vsir_program_iterator_next(it);
        }
    }

    return VKD3D_OK;
}

static enum vkd3d_result flattener_flatten_phases(struct hull_flattener *normaliser)
{
    struct vsir_program_iterator it = vsir_program_iterator(&normaliser->program->instructions);
    struct vsir_program_iterator phase_body_it;
    struct vkd3d_shader_instruction *ins;
    bool b, phase_body_it_valid = false;
    unsigned int instruction_count = 0;
    unsigned int instance_count = 0;
    enum vkd3d_result res;

    normaliser->phase = VSIR_OP_INVALID;
    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        if (vsir_opcode_is_fork_or_join_phase(ins->opcode))
        {
            b = vsir_opcode_is_fork_or_join_phase(normaliser->phase);
            /* Reset the phase info. */
            phase_body_it_valid = false;
            normaliser->phase = ins->opcode;
            instance_count = 1;
            instruction_count = 0;
            /* Leave the first occurrence and delete the rest. */
            if (b)
                vkd3d_shader_instruction_make_nop(ins);
            continue;
        }
        else if (ins->opcode == VSIR_OP_DCL_HS_FORK_PHASE_INSTANCE_COUNT
                || ins->opcode == VSIR_OP_DCL_HS_JOIN_PHASE_INSTANCE_COUNT)
        {
            instance_count = ins->declaration.count + !ins->declaration.count;
            vkd3d_shader_instruction_make_nop(ins);
            ++instruction_count;
            continue;
        }

        if (normaliser->phase == VSIR_OP_INVALID)
            continue;

        if (!phase_body_it_valid && !vsir_instruction_is_dcl(ins))
        {
            phase_body_it_valid = true;
            phase_body_it = it;
            instruction_count = 0;
        }

        if (ins->opcode == VSIR_OP_RET)
        {
            normaliser->last_ret_location = ins->location;
            vkd3d_shader_instruction_make_nop(ins);
            it = phase_body_it;
            if ((res = flattener_replicate_location(normaliser, &it,
                    instance_count, instruction_count)) < 0)
                return res;
            phase_body_it_valid = false;
        }
        else
        {
            ++instruction_count;
        }
    }

    return VKD3D_OK;
}

static enum vkd3d_result vsir_program_flatten_hull_shader_phases(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    struct hull_flattener flattener = {program};
    struct vkd3d_shader_instruction *ins;
    enum vkd3d_result result = VKD3D_OK;

    bitmap_clear(program->io_dcls, VSIR_REGISTER_FORKINSTID);
    bitmap_clear(program->io_dcls, VSIR_REGISTER_JOININSTID);

    flattener.orig_ssa_count = program->ssa_count;
    if (!(flattener.ssa_map = vkd3d_calloc(flattener.orig_ssa_count, sizeof(*flattener.ssa_map))))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    result = flattener_flatten_phases(&flattener);
    vkd3d_free(flattener.ssa_map);
    flattener.ssa_map = NULL;

    if (result < 0)
        return result;

    if (flattener.phase != VSIR_OP_INVALID)
    {
        if (!(ins = vsir_program_append(program)))
            return VKD3D_ERROR_OUT_OF_MEMORY;
        vsir_instruction_init(ins, &flattener.last_ret_location, VSIR_OP_RET);
    }

    return result;
}

struct control_point_normaliser
{
    struct vsir_program *program;
    enum vkd3d_shader_opcode phase;
};

struct vsir_src_operand *vsir_program_create_outpointid_param(struct vsir_program *program)
{
    struct vsir_src_operand *rel_addr;

    if (!(rel_addr = vsir_program_get_src_operands(program, 1)))
    {
        ERR("Failed to allocate source operand.\n");
        return NULL;
    }

    vsir_operand_init(&rel_addr->reg, VSIR_REGISTER_OUTPOINTID, VSIR_DATA_U32, 0);
    rel_addr->swizzle = 0;
    rel_addr->modifiers = 0;

    return rel_addr;
}

static bool vsir_dst_operand_normalise_outpointid(struct vsir_dst_operand *dst,
        struct control_point_normaliser *normaliser)
{
    struct vsir_operand *reg = &dst->reg;

    if (vsir_opcode_is_control_point_phase(normaliser->phase) && reg->type == VSIR_REGISTER_OUTPUT)
    {
        /* The TPF reader validates idx_count. */
        VKD3D_ASSERT(reg->idx_count == 1);
        reg->idx[1] = reg->idx[0];
        /* The control point id param is implicit here. Avoid later complications by inserting it. */
        reg->idx[0].offset = 0;
        if (!(reg->idx[0].rel_addr = vsir_program_create_outpointid_param(normaliser->program)))
            return false;
        ++reg->idx_count;
    }
    return true;
}

static enum vkd3d_result control_point_normaliser_emit_hs_input(struct control_point_normaliser *normaliser,
        const struct vsir_signature *s, struct vsir_program_iterator *dst_it,
        const struct vkd3d_shader_location *location)
{
    const struct vsir_signature_element *e;
    struct vkd3d_shader_instruction *ins;
    unsigned int i, count = 2;

    for (i = 0; i < s->element_count; ++i)
        count += !!s->elements[i].used_mask;

    if (!(ins = vsir_program_iterator_insert_before_and_move(dst_it, count)))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    vsir_instruction_init(ins, location, VSIR_OP_HS_CONTROL_POINT_PHASE);

    ins = vsir_program_iterator_next(dst_it);

    for (i = 0; i < s->element_count; ++i)
    {
        e = &s->elements[i];
        if (!e->used_mask)
            continue;

        vsir_instruction_init(ins, location, VSIR_OP_MOV);
        ins->dst = vsir_program_get_dst_operands(normaliser->program, 1);
        ins->dst_count = 1;
        ins->src = vsir_program_get_src_operands(normaliser->program, 1);
        ins->src_count = 1;

        if (!ins->dst || ! ins->src)
        {
            WARN("Failed to allocate dst/src param.\n");
            return VKD3D_ERROR_OUT_OF_MEMORY;
        }

        vsir_dst_operand_init_io(&ins->dst[0], VSIR_REGISTER_OUTPUT, e, 2);
        ins->dst[0].reg.dimension = VSIR_DIMENSION_VEC4;
        ins->dst[0].reg.idx[0].offset = 0;
        if (!(ins->dst[0].reg.idx[0].rel_addr = vsir_program_create_outpointid_param(normaliser->program)))
            return VKD3D_ERROR_OUT_OF_MEMORY;
        ins->dst[0].reg.idx[1].offset = e->register_index;

        vsir_src_operand_init_io(&ins->src[0], VSIR_REGISTER_INPUT, e, 2);
        ins->src[0].reg.dimension = VSIR_DIMENSION_VEC4;
        ins->src[0].reg.idx[0].offset = 0;
        if (!(ins->src[0].reg.idx[0].rel_addr = vsir_program_create_outpointid_param(normaliser->program)))
            return VKD3D_ERROR_OUT_OF_MEMORY;
        ins->src[0].reg.idx[1].offset = e->register_index;

        ins = vsir_program_iterator_next(dst_it);
    }

    vsir_instruction_init(ins, location, VSIR_OP_RET);

    return VKD3D_OK;
}

static enum vkd3d_result instruction_array_normalise_hull_shader_control_point_io(
        struct vsir_program *program, struct vsir_transformation_context *ctx)
{
    struct control_point_normaliser normaliser;
    struct vkd3d_shader_location location;
    struct vkd3d_shader_instruction *ins;
    struct vsir_program_iterator it;
    enum vkd3d_result ret;
    unsigned int i;

    VKD3D_ASSERT(program->normalisation_level == VSIR_NORMALISED_SM4);

    if (program->shader_version.type != VKD3D_SHADER_TYPE_HULL)
    {
        program->normalisation_level = VSIR_NORMALISED_HULL_CONTROL_POINT_IO;
        return VKD3D_OK;
    }

    normaliser.program = program;
    it = vsir_program_iterator(&normaliser.program->instructions);
    normaliser.phase = VSIR_OP_INVALID;

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        switch (ins->opcode)
        {
            case VSIR_OP_HS_CONTROL_POINT_PHASE:
            case VSIR_OP_HS_FORK_PHASE:
            case VSIR_OP_HS_JOIN_PHASE:
                normaliser.phase = ins->opcode;
                break;
            default:
                if (vsir_instruction_is_dcl(ins))
                    break;
                for (i = 0; i < ins->dst_count; ++i)
                {
                    if (!vsir_dst_operand_normalise_outpointid(&ins->dst[i], &normaliser))
                        return VKD3D_ERROR_OUT_OF_MEMORY;
                }
                break;
        }
    }

    normaliser.phase = VSIR_OP_INVALID;

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        switch (ins->opcode)
        {
            case VSIR_OP_HS_CONTROL_POINT_PHASE:
                program->normalisation_level = VSIR_NORMALISED_HULL_CONTROL_POINT_IO;
                return VKD3D_OK;
            case VSIR_OP_HS_FORK_PHASE:
            case VSIR_OP_HS_JOIN_PHASE:
                /* ins may be relocated if the instruction array expands. */
                location = ins->location;
                ret = control_point_normaliser_emit_hs_input(&normaliser, &program->input_signature, &it, &location);
                program->normalisation_level = VSIR_NORMALISED_HULL_CONTROL_POINT_IO;
                return ret;
            default:
                break;
        }
    }

    program->normalisation_level = VSIR_NORMALISED_HULL_CONTROL_POINT_IO;
    return VKD3D_OK;
}

struct io_normaliser_register_data
{
    struct
    {
        uint8_t register_count;
        uint32_t mask;
        uint32_t used_mask;
    } component[VKD3D_VEC4_SIZE];
};


struct io_normaliser
{
    struct vkd3d_shader_message_context *message_context;
    enum vkd3d_result result;
    enum vkd3d_shader_type shader_type;
    uint8_t major;
    struct vsir_signature *input_signature;
    struct vsir_signature *output_signature;
    struct vsir_signature *patch_constant_signature;
    struct vsir_normalisation_flags *normalisation_flags;

    enum vkd3d_shader_opcode phase;

    struct vsir_dst_operand *input_dcl_params[MAX_REG_OUTPUT];
    struct vsir_dst_operand *output_dcl_params[MAX_REG_OUTPUT];
    struct vsir_dst_operand *pc_dcl_params[MAX_REG_OUTPUT];
    struct io_normaliser_register_data input_range_map[MAX_REG_OUTPUT];
    struct io_normaliser_register_data output_range_map[MAX_REG_OUTPUT];
    struct io_normaliser_register_data pc_range_map[MAX_REG_OUTPUT];
    uint32_t vpos_ssa, vface_ssa;

    bool use_vocp;
};

static bool shader_signature_find_element_for_reg(const struct vsir_signature *signature,
        unsigned int reg_idx, unsigned int write_mask, unsigned int *element_idx)
{
    const struct vsir_signature_element *e;
    unsigned int i;

    for (i = 0; i < signature->element_count; ++i)
    {
        e = &signature->elements[i];
        if (e->register_index <= reg_idx && e->register_count > reg_idx - e->register_index
                && (e->mask & write_mask) == write_mask)
        {
            *element_idx = i;
            return true;
        }
    }

    return false;
}

struct vsir_signature_element *vsir_signature_find_element_for_reg(const struct vsir_signature *signature,
        unsigned int reg_idx, unsigned int write_mask)
{
    unsigned int element_idx;

    if (shader_signature_find_element_for_reg(signature, reg_idx, write_mask, &element_idx))
        return &signature->elements[element_idx];

    return NULL;
}

static unsigned int range_map_get_register_count(struct io_normaliser_register_data range_map[],
        unsigned int register_idx, uint32_t write_mask)
{
    return range_map[register_idx].component[vsir_write_mask_get_component_idx(write_mask)].register_count;
}

static enum vkd3d_result range_map_set_register_range(struct io_normaliser *normaliser,
        struct io_normaliser_register_data range_map[], unsigned int register_idx,
        unsigned int register_count, uint32_t mask, uint32_t used_mask, bool is_dcl_indexrange)
{
    unsigned int i, j, r, c, component_idx, component_count;

    VKD3D_ASSERT(mask <= VKD3DSP_WRITEMASK_ALL);
    component_idx = vsir_write_mask_get_component_idx(mask);
    component_count = vsir_write_mask_component_count(mask);

    VKD3D_ASSERT(register_idx < MAX_REG_OUTPUT && MAX_REG_OUTPUT - register_idx >= register_count);

    if (range_map[register_idx].component[component_idx].register_count > register_count && is_dcl_indexrange)
    {
        if (range_map[register_idx].component[component_idx].register_count == UINT8_MAX)
        {
            vkd3d_shader_error(normaliser->message_context, NULL,
                    VKD3D_SHADER_ERROR_VSIR_INVALID_SIGNATURE, "Conflicting index ranges.");
            return VKD3D_ERROR_INVALID_SHADER;
        }
        return VKD3D_OK;
    }
    if (range_map[register_idx].component[component_idx].register_count == register_count)
    {
        /* Already done. This happens when fxc splits a register declaration by
         * component(s). The dcl_indexrange instructions are split too. */
        return VKD3D_OK;
    }
    range_map[register_idx].component[component_idx].register_count = register_count;
    range_map[register_idx].component[component_idx].mask = mask;
    range_map[register_idx].component[component_idx].used_mask = used_mask;

    for (i = 0; i < register_count; ++i)
    {
        r = register_idx + i;
        for (j = !i; j < component_count; ++j)
        {
            c = component_idx + j;
            /* A synthetic patch constant range which overlaps an existing range can start upstream of it
             * for fork/join phase instancing, but ranges declared by dcl_indexrange should not overlap.
             * The latter is validated in the TPF reader. */
            if (range_map[r].component[c].register_count && is_dcl_indexrange)
            {
                vkd3d_shader_error(normaliser->message_context, NULL,
                        VKD3D_SHADER_ERROR_VSIR_INVALID_SIGNATURE, "Conflicting index ranges.");
                return VKD3D_ERROR_INVALID_SHADER;
            }
            range_map[r].component[c].register_count = UINT8_MAX;
            range_map[r].component[c].mask = mask;
            range_map[r].component[c].used_mask = used_mask;
        }
    }

    return VKD3D_OK;
}

static enum vkd3d_result io_normaliser_add_index_range(struct io_normaliser *normaliser,
        const struct vkd3d_shader_instruction *ins)
{
    const struct vkd3d_shader_index_range *range = &ins->declaration.index_range;
    const struct vsir_operand *reg = &range->dst.reg;
    struct io_normaliser_register_data *range_map;
    const struct vsir_signature *signature;
    uint32_t mask, used_mask;
    unsigned int reg_idx, i;

    switch (reg->type)
    {
        case VSIR_REGISTER_INPUT:
        case VSIR_REGISTER_INCONTROLPOINT:
            range_map = normaliser->input_range_map;
            signature = normaliser->input_signature;
            break;
        case VSIR_REGISTER_OUTCONTROLPOINT:
            range_map = normaliser->output_range_map;
            signature = normaliser->output_signature;
            break;
        case VSIR_REGISTER_OUTPUT:
            if (!vsir_opcode_is_fork_or_join_phase(normaliser->phase))
            {
                range_map = normaliser->output_range_map;
                signature = normaliser->output_signature;
                break;
            }
            /* fall through */
        case VSIR_REGISTER_PATCHCONST:
            range_map = normaliser->pc_range_map;
            signature = normaliser->patch_constant_signature;
            break;
        default:
            /* Validated in the TPF reader. */
            vkd3d_unreachable();
    }

    reg_idx = reg->idx[reg->idx_count - 1].offset;
    mask = range->dst.write_mask;
    used_mask = 0;

    for (i = 0; i < range->register_count; ++i)
    {
        struct vsir_signature_element *element;

        if ((element = vsir_signature_find_element_for_reg(signature, reg_idx + i, mask)))
        {
            mask |= element->mask;
            used_mask |= element->used_mask;
        }
    }

    return range_map_set_register_range(normaliser, range_map, reg_idx, range->register_count, mask, used_mask, true);
}

static int signature_element_mask_compare(const void *a, const void *b)
{
    const struct vsir_signature_element *e = a, *f = b;
    int ret;

    return (ret = vkd3d_u32_compare(e->mask, f->mask)) ? ret : vkd3d_u32_compare(e->register_index, f->register_index);
}

static bool sysval_semantics_should_merge(const struct vsir_signature_element *e,
        const struct vsir_signature_element *f)
{
    if (e->sysval_semantic < VKD3D_SHADER_SV_TESS_FACTOR_QUADEDGE
            || e->sysval_semantic > VKD3D_SHADER_SV_TESS_FACTOR_LINEDEN)
        return false;

    return e->sysval_semantic == f->sysval_semantic
            /* Line detail and density must be merged together to match the SPIR-V array.
             * This deletes one of the two sysvals, but these are not used. */
            || (e->sysval_semantic == VKD3D_SHADER_SV_TESS_FACTOR_LINEDET
            && f->sysval_semantic == VKD3D_SHADER_SV_TESS_FACTOR_LINEDEN)
            || (e->sysval_semantic == VKD3D_SHADER_SV_TESS_FACTOR_LINEDEN
            && f->sysval_semantic == VKD3D_SHADER_SV_TESS_FACTOR_LINEDET);
}

/* Merge tess factor sysvals because they are an array in SPIR-V. */
static enum vkd3d_result shader_signature_map_patch_constant_index_ranges(struct io_normaliser *normaliser,
        struct vsir_signature *s, struct io_normaliser_register_data range_map[])
{
    struct vsir_signature_element *e, *f;
    unsigned int i, j, register_count;
    enum vkd3d_result ret;

    qsort(s->elements, s->element_count, sizeof(s->elements[0]), signature_element_mask_compare);

    for (i = 0; i < s->element_count; i += register_count)
    {
        uint32_t used_mask;

        e = &s->elements[i];
        register_count = 1;

        if (!e->sysval_semantic)
            continue;

        used_mask = e->used_mask;
        for (j = i + 1; j < s->element_count; ++j, ++register_count)
        {
            f = &s->elements[j];
            if (f->register_index != e->register_index + register_count || !sysval_semantics_should_merge(e, f))
                break;
            used_mask |= f->used_mask;
        }
        if (register_count < 2)
            continue;

        if ((ret = range_map_set_register_range(normaliser, range_map,
                e->register_index, register_count, e->mask, used_mask, false)) < 0)
            return ret;
    }

    return VKD3D_OK;
}

static int signature_element_register_compare(const void *a, const void *b)
{
    const struct vsir_signature_element *e = a, *f = b;
    int ret;

    if ((ret = vkd3d_u32_compare(e->register_index, f->register_index)))
        return ret;

    /* System values like SV_RenderTargetArrayIndex and SV_ViewPortArrayIndex
     * can get packed into the same I/O register as non-system values, but
     * only at the end. E.g.:
     *
     *     vs_4_0
     *     ...
     *     .output
     *     ...
     *     .param B.x, o1.x, uint
     *     .param C.y, o1.y, uint
     *     .param SV_RenderTargetArrayIndex.z, o1.z, uint, RTINDEX
     *     .text
     *     ...
     *     mov o1.xy, v1.xyxx
     *     mov o1.z, v1.z
     *     ret
     *
     * Because I/O normalisation doesn't split writes like the mov to o1.xy
     * above, we want to make sure that o1.x and o1.y continue to be packed
     * into a single register after I/O normalisation, so we order system
     * values after non-system values here, allowing the non-system values to
     * get merged into a single register. */
    return vkd3d_u32_compare(f->sysval_semantic, e->sysval_semantic);
}

static int signature_element_index_compare(const void *a, const void *b)
{
    const struct vsir_signature_element *e = a, *f = b;

    return vkd3d_u32_compare(e->sort_index, f->sort_index);
}

static enum vkd3d_result vsir_signature_merge(struct io_normaliser *normaliser,
        struct vsir_signature *s, struct io_normaliser_register_data range_map[], bool is_patch_constant)
{
    unsigned int i, j, element_count, new_count, register_count;
    struct vsir_signature_element *elements;
    struct vsir_signature_element *e, *f;
    enum vkd3d_result ret = VKD3D_OK;
    bool used;

    element_count = s->element_count;
    if (!(elements = vkd3d_malloc(element_count * sizeof(*elements))))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    if (element_count)
        memcpy(elements, s->elements, element_count * sizeof(*elements));

    for (i = 0; i < element_count; ++i)
        elements[i].sort_index = i;

    qsort(elements, element_count, sizeof(elements[0]), signature_element_register_compare);

    for (i = 0, new_count = 0; i < element_count; i = j, elements[new_count++] = *e)
    {
        e = &elements[i];
        j = i + 1;

        if (e->register_index == ~0u)
            continue;

        /* Do not merge if the register index will be relative-addressed. */
        if (range_map_get_register_count(range_map, e->register_index, e->mask) > 1)
            continue;

        used = e->used_mask;

        for (; j < element_count; ++j)
        {
            f = &elements[j];

            /* Merge different components of the same register unless sysvals are different,
             * or it will be relative-addressed. */
            if (f->register_index != e->register_index || f->sysval_semantic != e->sysval_semantic
                    || range_map_get_register_count(range_map, f->register_index, f->mask) > 1)
                break;

            TRACE("Merging %s, reg %u, mask %#x, sysval %#x with %s, mask %#x, sysval %#x.\n", e->semantic_name,
                    e->register_index, e->mask, e->sysval_semantic, f->semantic_name, f->mask, f->sysval_semantic);
            VKD3D_ASSERT(!(e->mask & f->mask));

            e->mask |= f->mask;
            e->used_mask |= f->used_mask;
            e->semantic_index = min(e->semantic_index, f->semantic_index);

            /* The first element may have no interpolation mode if it is unused. Elements which
             * actually have different interpolation modes are assigned different registers. */
            if (f->used_mask && !used)
            {
                if (e->interpolation_mode && e->interpolation_mode != f->interpolation_mode)
                    FIXME("Mismatching interpolation modes %u and %u.\n", e->interpolation_mode, f->interpolation_mode);
                else
                    e->interpolation_mode = f->interpolation_mode;
            }

            vsir_signature_element_cleanup(f);
        }
    }
    element_count = new_count;
    vkd3d_free(s->elements);
    s->elements = elements;
    s->element_count = element_count;

    if (is_patch_constant
            && (ret = shader_signature_map_patch_constant_index_ranges(normaliser, s, range_map)) < 0)
        goto out;

    for (i = 0, new_count = 0; i < element_count; ++i)
    {
        e = &elements[i];
        register_count = 1;

        if (e->register_index >= MAX_REG_OUTPUT)
        {
            elements[new_count++] = *e;
            continue;
        }

        register_count = range_map_get_register_count(range_map, e->register_index, e->mask);

        if (register_count == UINT8_MAX)
        {
            TRACE("Register %u mask %#x semantic %s%u has already been merged, dropping it.\n",
                    e->register_index, e->mask, e->semantic_name, e->semantic_index);
            vsir_signature_element_cleanup(e);
            continue;
        }

        if (register_count > 0)
        {
            TRACE("Register %u mask %#x semantic %s%u is used as merge destination.\n",
                    e->register_index, e->mask, e->semantic_name, e->semantic_index);
            e->register_count = register_count;
            e->mask = range_map[e->register_index].component[vsir_write_mask_get_component_idx(e->mask)].mask;
            e->used_mask = range_map[e->register_index].component[vsir_write_mask_get_component_idx(e->mask)].used_mask;
        }

        elements[new_count++] = *e;
    }
    s->element_count = new_count;

out:
    /* Restoring the original order is required for sensible trace output. */
    qsort(s->elements, s->element_count, sizeof(elements[0]), signature_element_index_compare);

    return ret;
}

static unsigned int vsir_operand_normalise_arrayed_addressing(struct vsir_operand *reg,
        unsigned int id_idx, unsigned int register_index)
{
    VKD3D_ASSERT(id_idx < ARRAY_SIZE(reg->idx) - 1);

    /* Make room for the array index at the front of the array. */
    ++id_idx;
    memmove(&reg->idx[1], &reg->idx[0], id_idx * sizeof(reg->idx[0]));

    /* The array index inherits the register relative address, but is offsetted
     * by the signature element register index. */
    reg->idx[0].rel_addr = reg->idx[id_idx].rel_addr;
    reg->idx[0].offset = reg->idx[id_idx].offset - register_index;
    reg->idx[id_idx].rel_addr = NULL;

    /* The signature index offset will be fixed in the caller. */

    return id_idx;
}

static bool vsir_dst_operand_io_normalise(struct vsir_dst_operand *dst,
        struct io_normaliser *normaliser, struct vkd3d_shader_instruction *ins)
{
    unsigned int id_idx, reg_idx, write_mask, element_idx;
    const struct vsir_signature_element *e;
    const struct vsir_signature *signature;
    struct vsir_operand *reg = &dst->reg;

    write_mask = dst->write_mask;

    switch (reg->type)
    {
        case VSIR_REGISTER_OUTPUT:
            reg_idx = reg->idx[reg->idx_count - 1].offset;
            if (vsir_opcode_is_fork_or_join_phase(normaliser->phase))
            {
                signature = normaliser->patch_constant_signature;
                /* Convert patch constant outputs to the patch constant register type to avoid the need
                 * to convert compiler symbols when accessed as inputs in a later stage. */
                reg->type = VSIR_REGISTER_PATCHCONST;
            }
            else
            {
                signature = normaliser->output_signature;
            }
            break;

        case VSIR_REGISTER_PATCHCONST:
            reg_idx = reg->idx[reg->idx_count - 1].offset;
            signature = normaliser->patch_constant_signature;
            break;

        case VSIR_REGISTER_TEXCRDOUT:
        case VSIR_REGISTER_COLOROUT:
            reg_idx = reg->idx[0].offset;
            signature = normaliser->output_signature;
            reg->type = VSIR_REGISTER_OUTPUT;
            break;

        case VSIR_REGISTER_INCONTROLPOINT:
        case VSIR_REGISTER_INPUT:
            reg_idx = reg->idx[reg->idx_count - 1].offset;
            signature = normaliser->input_signature;
            reg->type = VSIR_REGISTER_INPUT;
            break;

        case VSIR_REGISTER_ATTROUT:
            reg_idx = SM1_COLOR_REGISTER_OFFSET + reg->idx[0].offset;
            signature = normaliser->output_signature;
            reg->type = VSIR_REGISTER_OUTPUT;
            break;

        case VSIR_REGISTER_RASTOUT:
            /* Fog and point size are scalar, but fxc/d3dcompiler emits a full
             * write mask when writing to them. */
            if (reg->idx[0].offset > 0)
            {
                write_mask = VKD3DSP_WRITEMASK_0;
                dst->write_mask = write_mask;
            }
            /* Leave point size as a system value for the backends to consume. */
            if (reg->idx[0].offset == VSIR_RASTOUT_POINT_SIZE)
            {
                reg->type = VSIR_REGISTER_OUT_POINT_SIZE;
                reg->idx_count = 0;
                return true;
            }
            reg_idx = SM1_RASTOUT_REGISTER_OFFSET + reg->idx[0].offset;
            signature = normaliser->output_signature;
            reg->type = VSIR_REGISTER_OUTPUT;
            break;

        default:
            return true;
    }

    id_idx = reg->idx_count - 1;
    if (!shader_signature_find_element_for_reg(signature, reg_idx, write_mask, &element_idx))
    {
        vkd3d_shader_error(normaliser->message_context, &ins->location, VKD3D_SHADER_ERROR_VSIR_INVALID_SIGNATURE,
                "Unable to resolve I/O register type %#x, index %u, write mask %#x, to a signature element.",
                reg->type, reg_idx, write_mask);
        normaliser->result = VKD3D_ERROR_INVALID_SHADER;
        return false;
    }
    e = &signature->elements[element_idx];

    if (vsir_signature_element_is_array(e, normaliser->normalisation_flags))
        id_idx = vsir_operand_normalise_arrayed_addressing(reg, id_idx, e->register_index);

    /* Replace the register index with the signature element index */
    reg->idx[id_idx].offset = element_idx;
    reg->idx_count = id_idx + 1;

    return true;
}

static void vsir_src_operand_io_normalise(struct vsir_src_operand *src,
        struct io_normaliser *normaliser, struct vkd3d_shader_instruction *ins)
{
    unsigned int i, id_idx, reg_idx, write_mask, element_idx, component_idx;
    const struct vsir_signature_element *e;
    const struct vsir_signature *signature;
    struct vsir_operand *reg = &src->reg;

    /* Input/output registers from one phase can be used as inputs in
     * subsequent phases. Specifically:
     *
     *   - Control phase inputs are available as "vicp" in fork and join
     *     phases.
     *   - Control phase outputs are available as "vocp" in fork and join
     *     phases.
     *   - Fork phase patch constants are available as "vpc" in join
     *     phases.
     *
     * We handle "vicp" here by converting INCONTROLPOINT src registers to
     * type INPUT so they match the control phase declarations. We handle
     * "vocp" by converting OUTCONTROLPOINT registers to type OUTPUT.
     * Merging fork and join phases handles "vpc". */

    switch (reg->type)
    {
        case VSIR_REGISTER_PATCHCONST:
            reg_idx = reg->idx[reg->idx_count - 1].offset;
            signature = normaliser->patch_constant_signature;
            break;

        case VSIR_REGISTER_INCONTROLPOINT:
            reg->type = VSIR_REGISTER_INPUT;
            /* fall through */
        case VSIR_REGISTER_INPUT:
            if (normaliser->major < 3 && normaliser->shader_type == VKD3D_SHADER_TYPE_PIXEL)
                reg_idx = SM1_COLOR_REGISTER_OFFSET + reg->idx[0].offset;
            else
                reg_idx = reg->idx[reg->idx_count - 1].offset;
            signature = normaliser->input_signature;
            break;

        case VSIR_REGISTER_OUTCONTROLPOINT:
            reg->type = VSIR_REGISTER_OUTPUT;
            if (vsir_opcode_is_fork_or_join_phase(normaliser->phase))
                normaliser->use_vocp = true;
            /* fall through */
        case VSIR_REGISTER_OUTPUT:
            reg_idx = reg->idx[reg->idx_count - 1].offset;
            signature = normaliser->output_signature;
            break;

        case VSIR_REGISTER_TEXTURE:
            reg->type = VSIR_REGISTER_INPUT;
            reg_idx = reg->idx[0].offset;
            signature = normaliser->input_signature;
            break;

        case VSIR_REGISTER_MISCTYPE:
            if (reg->idx[0].offset == 0)
            {
                reg->type = VSIR_REGISTER_SSA;
                reg->idx[0].offset = normaliser->vpos_ssa;
            }
            else if (reg->idx[0].offset == 1)
            {
                reg->type = VSIR_REGISTER_SSA;
                reg->idx[0].offset = normaliser->vface_ssa;
            }
            return;

        default:
            return;
    }

    id_idx = reg->idx_count - 1;
    write_mask = VKD3DSP_WRITEMASK_0 << vsir_swizzle_get_component(src->swizzle, 0);
    if (!shader_signature_find_element_for_reg(signature, reg_idx, write_mask, &element_idx))
    {
        vkd3d_shader_error(normaliser->message_context, &ins->location, VKD3D_SHADER_ERROR_VSIR_INVALID_SIGNATURE,
                "Unable to resolve I/O register type %#x, index %u, swizzle %#x, to a signature element.",
                reg->type, reg_idx, src->swizzle);
        normaliser->result = VKD3D_ERROR_INVALID_SHADER;
        return;
    }

    e = &signature->elements[element_idx];
    if (vsir_signature_element_is_array(e, normaliser->normalisation_flags))
        id_idx = vsir_operand_normalise_arrayed_addressing(reg, id_idx, e->register_index);
    reg->idx[id_idx].offset = element_idx;
    reg->idx_count = id_idx + 1;

    if ((component_idx = vsir_write_mask_get_component_idx(e->mask)))
    {
        for (i = 0; i < VKD3D_VEC4_SIZE; ++i)
        {
            if (vsir_swizzle_get_component(src->swizzle, i))
                src->swizzle -= component_idx << VKD3D_SHADER_SWIZZLE_SHIFT(i);
        }
    }
}

static enum vkd3d_result io_normaliser_init_misctype(struct vsir_program_iterator *it,
        struct vsir_program *program, struct io_normaliser *normaliser)
{
    struct vkd3d_shader_location location = vsir_program_iterator_current(it)->location;
    const struct vsir_signature_element *element;
    struct vkd3d_shader_instruction *ins;
    unsigned int signature_idx;

    if (normaliser->shader_type != VKD3D_SHADER_TYPE_PIXEL || normaliser->major != 3)
        return VKD3D_OK;

    if (vsir_signature_find_sysval(normaliser->input_signature, VKD3D_SHADER_SV_POSITION, 0, &signature_idx))
    {
        element = &normaliser->input_signature->elements[signature_idx];

        /* sm4 (and therefore vsir) SV_Position returns the pixel center,
         * i.e. coordinates ending in .5, but vPos should return integer
         * coordinates. Take the floor. */

        if (!(ins = vsir_program_iterator_insert_before_and_move(it, 1)))
            return VKD3D_ERROR_OUT_OF_MEMORY;
        normaliser->vpos_ssa = program->ssa_count++;
        if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_ROUND_Z, 1, 1))
        {
            vsir_instruction_init(ins, &location, VSIR_OP_NOP);
            return VKD3D_ERROR_OUT_OF_MEMORY;
        }
        vsir_dst_operand_init_ssa_f32v4(&ins->dst[0], normaliser->vpos_ssa);
        vsir_src_operand_init_io(&ins->src[0], VSIR_REGISTER_INPUT, element, 1);
        ins->src[0].reg.idx[0].offset = signature_idx;
        vsir_program_iterator_next(it);
    }

    if (vsir_signature_find_sysval(normaliser->input_signature, VKD3D_SHADER_SV_IS_FRONT_FACE, 0, &signature_idx))
    {
        element = &normaliser->input_signature->elements[signature_idx];

        /* sm4 (and therefore vsir) SV_IsFrontFace returns ~0u for front
         * and 0 for back. vFace returns 1.0 for front and -1.0 for back. */

        if (!(ins = vsir_program_iterator_insert_before_and_move(it, 1)))
            return VKD3D_ERROR_OUT_OF_MEMORY;
        normaliser->vface_ssa = program->ssa_count++;
        if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_MOVC, 1, 3))
        {
            vsir_instruction_init(ins, &location, VSIR_OP_NOP);
            return VKD3D_ERROR_OUT_OF_MEMORY;
        }
        vsir_dst_operand_init_ssa_f32v4(&ins->dst[0], normaliser->vface_ssa);
        vsir_src_operand_init_io(&ins->src[0], VSIR_REGISTER_INPUT, element, 1);
        ins->src[0].reg.idx[0].offset = signature_idx;
        ins->src[0].reg.data_type = VSIR_DATA_U32;
        vsir_src_operand_init_const_f32(&ins->src[1], 1.0f);
        vsir_src_operand_init_const_f32(&ins->src[2], -1.0f);
        vsir_program_iterator_next(it);
    }

    return VKD3D_OK;
}

static void shader_instruction_normalise_io_params(struct vkd3d_shader_instruction *ins,
        struct io_normaliser *normaliser)
{
    unsigned int i;

    switch (ins->opcode)
    {
        case VSIR_OP_HS_CONTROL_POINT_PHASE:
        case VSIR_OP_HS_FORK_PHASE:
        case VSIR_OP_HS_JOIN_PHASE:
            normaliser->phase = ins->opcode;
            memset(normaliser->input_dcl_params, 0, sizeof(normaliser->input_dcl_params));
            memset(normaliser->output_dcl_params, 0, sizeof(normaliser->output_dcl_params));
            memset(normaliser->pc_dcl_params, 0, sizeof(normaliser->pc_dcl_params));
            break;
        default:
            if (vsir_instruction_is_dcl(ins))
                break;
            for (i = 0; i < ins->dst_count; ++i)
            {
                vsir_dst_operand_io_normalise(&ins->dst[i], normaliser, ins);
            }
            for (i = 0; i < ins->src_count; ++i)
            {
                vsir_src_operand_io_normalise(&ins->src[i], normaliser, ins);
            }
            break;
    }
}

static enum vkd3d_result vsir_program_normalise_io_registers(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct io_normaliser normaliser = {ctx->message_context, VKD3D_OK};
    struct vkd3d_shader_instruction *ins;
    bool misctype_initialized = false;
    enum vkd3d_result ret;

    VKD3D_ASSERT(program->normalisation_level == VSIR_NORMALISED_HULL_CONTROL_POINT_IO);

    normaliser.phase = VSIR_OP_INVALID;
    normaliser.shader_type = program->shader_version.type;
    normaliser.major = program->shader_version.major;
    normaliser.input_signature = &program->input_signature;
    normaliser.output_signature = &program->output_signature;
    normaliser.patch_constant_signature = &program->patch_constant_signature;
    normaliser.normalisation_flags = &program->normalisation_flags;
    normaliser.vpos_ssa = normaliser.vface_ssa = ~0u;

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        switch (ins->opcode)
        {
            case VSIR_OP_DCL_INDEX_RANGE:
                if ((ret = io_normaliser_add_index_range(&normaliser, ins)) < 0)
                    return ret;
                vkd3d_shader_instruction_make_nop(ins);
                break;
            case VSIR_OP_HS_CONTROL_POINT_PHASE:
            case VSIR_OP_HS_FORK_PHASE:
            case VSIR_OP_HS_JOIN_PHASE:
                normaliser.phase = ins->opcode;
                break;
            default:
                if (!misctype_initialized && ins->opcode != VSIR_OP_NOP)
                {
                    if ((ret = io_normaliser_init_misctype(&it, program, &normaliser)))
                        return ret;
                    misctype_initialized = true;
                    ins = vsir_program_iterator_current(&it);
                }
                break;
        }
    }

    if ((ret = vsir_signature_merge(&normaliser, &program->input_signature, normaliser.input_range_map, false)) < 0
            || (ret = vsir_signature_merge(&normaliser, &program->output_signature,
                    normaliser.output_range_map, false)) < 0
            || (ret = vsir_signature_merge(&normaliser, &program->patch_constant_signature,
                    normaliser.pc_range_map, true)) < 0)
        return ret;

    normaliser.phase = VSIR_OP_INVALID;
    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        shader_instruction_normalise_io_params(ins, &normaliser);
    }

    program->use_vocp = normaliser.use_vocp;
    program->normalisation_level = VSIR_NORMALISED_SM6;
    return normaliser.result;
}

struct flat_constant_def
{
    enum vkd3d_shader_d3dbc_constant_register set;
    uint32_t index;
    uint32_t value[4];
};

struct flat_constants_normaliser
{
    struct flat_constant_def *defs;
    size_t def_count, defs_capacity;
};

static bool get_flat_constant_register_type(const struct vsir_operand *reg,
        enum vkd3d_shader_d3dbc_constant_register *set, uint32_t *index, struct vsir_src_operand **rel_addr)
{
    static const struct
    {
        enum vsir_register_type type;
        enum vkd3d_shader_d3dbc_constant_register set;
    }
    regs[] =
    {
        {VSIR_REGISTER_CONST,     VKD3D_SHADER_D3DBC_FLOAT_CONSTANT_REGISTER},
        {VSIR_REGISTER_CONSTINT,  VKD3D_SHADER_D3DBC_INT_CONSTANT_REGISTER},
        {VSIR_REGISTER_CONSTBOOL, VKD3D_SHADER_D3DBC_BOOL_CONSTANT_REGISTER},
    };

    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(regs); ++i)
    {
        if (reg->type == regs[i].type)
        {
            if (rel_addr)
                *rel_addr = reg->idx[0].rel_addr;
            *set = regs[i].set;
            *index = reg->idx[0].offset;
            return true;
        }
    }

    return false;
}

static void shader_register_normalise_flat_constants(struct vsir_src_operand *src,
        const struct flat_constants_normaliser *normaliser)
{
    enum vkd3d_shader_d3dbc_constant_register set;
    struct vsir_src_operand *rel_addr;
    unsigned int c;
    uint32_t index;
    size_t i, j;

    if (!get_flat_constant_register_type(&src->reg, &set, &index, &rel_addr))
        return;

    for (i = 0; i < normaliser->def_count; ++i)
    {
        if (normaliser->defs[i].set == set && normaliser->defs[i].index == index)
        {
            src->reg.type = VSIR_REGISTER_IMMCONST;
            src->reg.idx_count = 0;
            src->reg.dimension = VSIR_DIMENSION_VEC4;
            for (j = 0; j < 4; ++j)
            {
                c = vsir_swizzle_get_component(src->swizzle, j);
                src->reg.u.immconst_u32[j] = normaliser->defs[i].value[c];
            }
            src->swizzle = VKD3D_SHADER_NO_SWIZZLE;
            return;
        }
    }

    src->reg.type = VSIR_REGISTER_CONSTBUFFER;
    src->reg.idx[0].offset = set; /* register ID */
    src->reg.idx[0].rel_addr = NULL;
    src->reg.idx[1].offset = set; /* register index */
    src->reg.idx[1].rel_addr = NULL;
    src->reg.idx[2].offset = index; /* buffer index */
    src->reg.idx[2].rel_addr = rel_addr;
    src->reg.idx_count = 3;
}

static enum vkd3d_result vsir_program_normalise_flat_constants(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct flat_constants_normaliser normaliser = {0};
    struct vkd3d_shader_instruction *ins;
    unsigned int i;

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        if (ins->opcode == VSIR_OP_DEF || ins->opcode == VSIR_OP_DEFI || ins->opcode == VSIR_OP_DEFB)
        {
            struct flat_constant_def *def;

            if (!vkd3d_array_reserve((void **)&normaliser.defs, &normaliser.defs_capacity,
                    normaliser.def_count + 1, sizeof(*normaliser.defs)))
            {
                vkd3d_free(normaliser.defs);
                return VKD3D_ERROR_OUT_OF_MEMORY;
            }

            def = &normaliser.defs[normaliser.def_count++];

            get_flat_constant_register_type(&ins->dst[0].reg, &def->set, &def->index, NULL);
            for (i = 0; i < 4; ++i)
            {
                def->value[i] = ins->src[0].reg.u.immconst_u32[i];
            }

            vkd3d_shader_instruction_make_nop(ins);
        }
        else
        {
            for (i = 0; i < ins->src_count; ++i)
            {
                shader_register_normalise_flat_constants(&ins->src[i], &normaliser);
            }
        }
    }

    vkd3d_free(normaliser.defs);
    return VKD3D_OK;
}

static enum vkd3d_result vsir_program_remove_dead_code(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct vkd3d_shader_instruction *ins;
    bool dead = false;
    size_t depth = 0;

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        switch (ins->opcode)
        {
            case VSIR_OP_IF:
            case VSIR_OP_LOOP:
            case VSIR_OP_SWITCH:
                if (dead)
                {
                    vkd3d_shader_instruction_make_nop(ins);
                    ++depth;
                }
                break;

            case VSIR_OP_ENDIF:
            case VSIR_OP_ENDLOOP:
            case VSIR_OP_ENDSWITCH:
            case VSIR_OP_ELSE:
                if (dead)
                {
                    if (depth > 0)
                    {
                        if (ins->opcode != VSIR_OP_ELSE)
                            --depth;
                        vkd3d_shader_instruction_make_nop(ins);
                    }
                    else
                    {
                        dead = false;
                    }
                }
                break;

            /* `depth' is counted with respect to where the dead code
             * segment began. So it starts at zero and it signals the
             * termination of the dead code segment when it would
             * become negative. */
            case VSIR_OP_BREAK:
            case VSIR_OP_RET:
            case VSIR_OP_CONTINUE:
                if (dead)
                {
                    vkd3d_shader_instruction_make_nop(ins);
                }
                else
                {
                    dead = true;
                    depth = 0;
                }
                break;

            /* If `case' or `default' appears at zero depth, it means
             * that they are a possible target for the corresponding
             * switch, so the code is live again. */
            case VSIR_OP_CASE:
            case VSIR_OP_DEFAULT:
                if (dead)
                {
                    if (depth == 0)
                        dead = false;
                    else
                        vkd3d_shader_instruction_make_nop(ins);
                }
                break;

            /* Phase instructions can only appear in hull shaders and
             * outside of any block. When a phase returns, control is
             * moved to the following phase, so they make code live
             * again. */
            case VSIR_OP_HS_CONTROL_POINT_PHASE:
            case VSIR_OP_HS_FORK_PHASE:
            case VSIR_OP_HS_JOIN_PHASE:
                dead = false;
                break;

            default:
                if (dead)
                    vkd3d_shader_instruction_make_nop(ins);
                break;
        }
    }

    return VKD3D_OK;
}

/* NOTE: This invalidates all iterators, since the position of the
 * vkd3d_shader_instruction_array itself changes. */
static void vsir_program_replace_instructions(struct vsir_program *program,
        struct vkd3d_shader_instruction_array *array)
{
    shader_instruction_array_cleanup(&program->instructions);

    program->instructions = *array;
    memset(array, 0, sizeof(*array));
}

struct cf_flattener_if_info
{
    struct vsir_src_operand *false_param;
    unsigned int id;
    uint32_t merge_block_id;
    unsigned int else_block_id;
};

struct cf_flattener_loop_info
{
    unsigned int header_block_id;
    unsigned int continue_block_id;
    uint32_t merge_block_id;
};

struct cf_flattener_switch_case
{
    unsigned int value;
    unsigned int block_id;
};

struct cf_flattener_switch_info
{
    struct vsir_program_iterator ins_it;
    const struct vsir_src_operand *condition;
    unsigned int id;
    unsigned int merge_block_id;
    unsigned int default_block_id;
    struct cf_flattener_switch_case *cases;
    size_t cases_size;
    unsigned int cases_count;
};

struct cf_flattener_info
{
    union
    {
        struct cf_flattener_if_info if_;
        struct cf_flattener_loop_info loop;
        struct cf_flattener_switch_info switch_;
    } u;

    enum
    {
        VKD3D_BLOCK_IF,
        VKD3D_BLOCK_LOOP,
        VKD3D_BLOCK_SWITCH,
    } current_block;
    bool inside_block;
};

struct cf_flattener
{
    struct vsir_program *program;

    struct vkd3d_shader_location location;
    enum vkd3d_result status;

    struct vkd3d_shader_instruction_array instructions;

    unsigned int block_id;
    const char **block_names;
    size_t block_name_capacity;
    size_t block_name_count;

    unsigned int branch_id;
    unsigned int loop_id;
    unsigned int switch_id;

    unsigned int control_flow_depth;
    struct cf_flattener_info *control_flow_info;
    size_t control_flow_info_size;
};

static void cf_flattener_set_error(struct cf_flattener *flattener, enum vkd3d_result error)
{
    if (flattener->status != VKD3D_OK)
        return;
    flattener->status = error;
}

static struct vkd3d_shader_instruction *cf_flattener_instruction_append(struct cf_flattener *flattener)
{
    struct vkd3d_shader_instruction *ins;

    if (!(ins = shader_instruction_array_append(&flattener->instructions)))
    {
        ERR("Failed to allocate instructions.\n");
        cf_flattener_set_error(flattener, VKD3D_ERROR_OUT_OF_MEMORY);
        return NULL;
    }
    return ins;
}

static bool cf_flattener_copy_instruction(struct cf_flattener *flattener,
        const struct vkd3d_shader_instruction *instruction)
{
    struct vkd3d_shader_instruction *dst_ins;

    if (instruction->opcode == VSIR_OP_NOP)
        return true;

    if (!(dst_ins = cf_flattener_instruction_append(flattener)))
        return false;

    *dst_ins = *instruction;
    return true;
}

static unsigned int cf_flattener_alloc_block_id(struct cf_flattener *flattener)
{
    return ++flattener->block_id;
}

static struct vsir_src_operand *instruction_src_params_alloc(struct vkd3d_shader_instruction *ins,
        unsigned int count, struct cf_flattener *flattener)
{
    struct vsir_src_operand *src;

    if (!(src = vsir_program_get_src_operands(flattener->program, count)))
    {
        cf_flattener_set_error(flattener, VKD3D_ERROR_OUT_OF_MEMORY);
        return NULL;
    }
    ins->src = src;
    ins->src_count = count;

    return src;
}

static void cf_flattener_emit_label(struct cf_flattener *flattener, unsigned int label_id)
{
    struct vkd3d_shader_instruction *ins;

    if (!(ins = cf_flattener_instruction_append(flattener)))
        return;
    if (!vsir_instruction_init_label(ins, &flattener->location, label_id, flattener->program))
    {
        vkd3d_shader_instruction_make_nop(ins);
        cf_flattener_set_error(flattener, VKD3D_ERROR_OUT_OF_MEMORY);
    }
}

/* For conditional branches, this returns the false target branch parameter. */
static struct vsir_src_operand *cf_flattener_emit_branch(struct cf_flattener *flattener,
        unsigned int merge_block_id, unsigned int continue_block_id, const struct vsir_src_operand *condition,
        unsigned int true_id, unsigned int false_id, unsigned int flags)
{
    struct vsir_src_operand *src, *false_branch;
    struct vkd3d_shader_instruction *ins;

    if (!(ins = cf_flattener_instruction_append(flattener)))
        return NULL;
    vsir_instruction_init(ins, &flattener->location, VSIR_OP_BRANCH);

    if (condition)
    {
        if (!(src = instruction_src_params_alloc(ins, 4 + !!continue_block_id, flattener)))
        {
            vkd3d_shader_instruction_make_nop(ins);
            return NULL;
        }
        src[0] = *condition;
        if (flags == VKD3D_SHADER_CONDITIONAL_OP_Z)
        {
            vsir_src_operand_init_label(&src[1], false_id);
            vsir_src_operand_init_label(&src[2], true_id);
            false_branch = &src[1];
        }
        else
        {
            vsir_src_operand_init_label(&src[1], true_id);
            vsir_src_operand_init_label(&src[2], false_id);
            false_branch = &src[2];
        }
        vsir_src_operand_init_label(&src[3], merge_block_id);
        if (continue_block_id)
            vsir_src_operand_init_label(&src[4], continue_block_id);
    }
    else
    {
        if (!(src = instruction_src_params_alloc(ins, merge_block_id ? 3 : 1, flattener)))
        {
            vkd3d_shader_instruction_make_nop(ins);
            return NULL;
        }
        vsir_src_operand_init_label(&src[0], true_id);
        if (merge_block_id)
        {
            /* An unconditional branch may only have merge information for a loop, which
             * must have both a merge block and continue block. */
            vsir_src_operand_init_label(&src[1], merge_block_id);
            vsir_src_operand_init_label(&src[2], continue_block_id);
        }
        false_branch = NULL;
    }

    return false_branch;
}

static void cf_flattener_emit_conditional_branch_and_merge(struct cf_flattener *flattener,
        const struct vsir_src_operand *condition, unsigned int true_id, unsigned int flags)
{
    unsigned int merge_block_id;

    merge_block_id = cf_flattener_alloc_block_id(flattener);
    cf_flattener_emit_branch(flattener, merge_block_id, 0, condition, true_id, merge_block_id, flags);
    cf_flattener_emit_label(flattener, merge_block_id);
}

static void cf_flattener_emit_unconditional_branch(struct cf_flattener *flattener, unsigned int target_block_id)
{
    cf_flattener_emit_branch(flattener, 0, 0, NULL, target_block_id, 0, 0);
}

static struct cf_flattener_info *cf_flattener_push_control_flow_level(struct cf_flattener *flattener)
{
    if (!vkd3d_array_reserve((void **)&flattener->control_flow_info, &flattener->control_flow_info_size,
            flattener->control_flow_depth + 1, sizeof(*flattener->control_flow_info)))
    {
        ERR("Failed to allocate control flow info structure.\n");
        cf_flattener_set_error(flattener, VKD3D_ERROR_OUT_OF_MEMORY);
        return NULL;
    }

    return &flattener->control_flow_info[flattener->control_flow_depth++];
}

static void cf_flattener_pop_control_flow_level(struct cf_flattener *flattener)
{
    struct cf_flattener_info *cf_info;

    cf_info = &flattener->control_flow_info[--flattener->control_flow_depth];
    memset(cf_info, 0, sizeof(*cf_info));
}

static struct cf_flattener_info *cf_flattener_find_innermost_loop(struct cf_flattener *flattener)
{
    int depth;

    for (depth = flattener->control_flow_depth - 1; depth >= 0; --depth)
    {
        if (flattener->control_flow_info[depth].current_block == VKD3D_BLOCK_LOOP)
            return &flattener->control_flow_info[depth];
    }

    return NULL;
}

static struct cf_flattener_info *cf_flattener_find_innermost_breakable_cf_construct(struct cf_flattener *flattener)
{
    int depth;

    for (depth = flattener->control_flow_depth - 1; depth >= 0; --depth)
    {
        if (flattener->control_flow_info[depth].current_block == VKD3D_BLOCK_LOOP
                || flattener->control_flow_info[depth].current_block == VKD3D_BLOCK_SWITCH)
            return &flattener->control_flow_info[depth];
    }

    return NULL;
}

static void VKD3D_PRINTF_FUNC(3, 4) cf_flattener_create_block_name(struct cf_flattener *flattener,
        unsigned int block_id, const char *fmt, ...)
{
    struct vkd3d_string_buffer buffer;
    size_t block_name_count;
    va_list args;

    --block_id;

    block_name_count = max(flattener->block_name_count, block_id + 1);
    if (!vkd3d_array_reserve((void **)&flattener->block_names, &flattener->block_name_capacity,
            block_name_count, sizeof(*flattener->block_names)))
        return;
    memset(&flattener->block_names[flattener->block_name_count], 0,
            (block_name_count - flattener->block_name_count) * sizeof(*flattener->block_names));
    flattener->block_name_count = block_name_count;

    vkd3d_string_buffer_init(&buffer);
    va_start(args, fmt);
    vkd3d_string_buffer_vprintf(&buffer, fmt, args);
    va_end(args);

    flattener->block_names[block_id] = buffer.buffer;
}

static enum vkd3d_result cf_flattener_iterate_instruction_array(struct cf_flattener *flattener,
        struct vkd3d_shader_message_context *message_context)
{
    struct vkd3d_shader_instruction_array *instructions;
    const struct vkd3d_shader_instruction *instruction;
    struct vsir_program *program = flattener->program;
    bool is_hull_shader, after_declarations_section;
    struct vkd3d_shader_instruction *dst_ins;
    struct vsir_program_iterator it;

    instructions = &program->instructions;
    is_hull_shader = program->shader_version.type == VKD3D_SHADER_TYPE_HULL;
    after_declarations_section = is_hull_shader;

    it = vsir_program_iterator(instructions);
    for (instruction = vsir_program_iterator_head(&it); instruction; instruction = vsir_program_iterator_next(&it))
    {
        unsigned int loop_header_block_id, loop_body_block_id, continue_block_id, merge_block_id, true_block_id;
        struct vsir_src_operand *src = instruction->src;
        struct cf_flattener_info *cf_info;

        flattener->location = instruction->location;

        /* Declarations should occur before the first code block, which in hull shaders is marked by the first
         * phase instruction, and in all other shader types begins with the first label instruction.
         * Declaring an indexable temp with function scope is not considered a declaration,
         * because it needs to live inside a function. */
        if (!after_declarations_section && instruction->opcode != VSIR_OP_NOP)
        {
            bool is_function_indexable = instruction->opcode == VSIR_OP_DCL_INDEXABLE_TEMP
                    && instruction->declaration.indexable_temp.has_function_scope;

            if (!vsir_instruction_is_dcl(instruction) || is_function_indexable)
            {
                after_declarations_section = true;
                cf_flattener_emit_label(flattener, cf_flattener_alloc_block_id(flattener));
            }
        }

        cf_info = flattener->control_flow_depth
                ? &flattener->control_flow_info[flattener->control_flow_depth - 1] : NULL;

        switch (instruction->opcode)
        {
            case VSIR_OP_HS_CONTROL_POINT_PHASE:
            case VSIR_OP_HS_FORK_PHASE:
            case VSIR_OP_HS_JOIN_PHASE:
                if (!cf_flattener_copy_instruction(flattener, instruction))
                    return VKD3D_ERROR_OUT_OF_MEMORY;
                if (instruction->opcode != VSIR_OP_HS_CONTROL_POINT_PHASE || !instruction->flags)
                    after_declarations_section = false;
                break;

            case VSIR_OP_LABEL:
                vkd3d_shader_error(message_context, &instruction->location,
                        VKD3D_SHADER_ERROR_VSIR_NOT_IMPLEMENTED,
                        "Aborting due to not yet implemented feature: Label instruction.");
                return VKD3D_ERROR_NOT_IMPLEMENTED;

            case VSIR_OP_IF:
                if (!(cf_info = cf_flattener_push_control_flow_level(flattener)))
                    return VKD3D_ERROR_OUT_OF_MEMORY;

                true_block_id = cf_flattener_alloc_block_id(flattener);
                merge_block_id = cf_flattener_alloc_block_id(flattener);
                cf_info->u.if_.false_param = cf_flattener_emit_branch(flattener, merge_block_id, 0,
                        src, true_block_id, merge_block_id, instruction->flags);
                if (!cf_info->u.if_.false_param)
                    return VKD3D_ERROR_OUT_OF_MEMORY;

                cf_flattener_emit_label(flattener, true_block_id);

                cf_info->u.if_.id = flattener->branch_id;
                cf_info->u.if_.merge_block_id = merge_block_id;
                cf_info->u.if_.else_block_id = 0;
                cf_info->inside_block = true;
                cf_info->current_block = VKD3D_BLOCK_IF;

                cf_flattener_create_block_name(flattener, merge_block_id, "branch%u_merge", flattener->branch_id);
                cf_flattener_create_block_name(flattener, true_block_id, "branch%u_true", flattener->branch_id);
                ++flattener->branch_id;
                break;

            case VSIR_OP_ELSE:
                if (cf_info->inside_block)
                    cf_flattener_emit_unconditional_branch(flattener, cf_info->u.if_.merge_block_id);

                cf_info->u.if_.else_block_id = cf_flattener_alloc_block_id(flattener);
                cf_info->u.if_.false_param->reg.idx[0].offset = cf_info->u.if_.else_block_id;

                cf_flattener_create_block_name(flattener,
                        cf_info->u.if_.else_block_id, "branch%u_false", cf_info->u.if_.id);
                cf_flattener_emit_label(flattener, cf_info->u.if_.else_block_id);

                cf_info->inside_block = true;
                break;

            case VSIR_OP_ENDIF:
                if (cf_info->inside_block)
                    cf_flattener_emit_unconditional_branch(flattener, cf_info->u.if_.merge_block_id);

                cf_flattener_emit_label(flattener, cf_info->u.if_.merge_block_id);

                cf_flattener_pop_control_flow_level(flattener);
                break;

            case VSIR_OP_LOOP:
                if (!(cf_info = cf_flattener_push_control_flow_level(flattener)))
                    return VKD3D_ERROR_OUT_OF_MEMORY;

                loop_header_block_id = cf_flattener_alloc_block_id(flattener);
                loop_body_block_id = cf_flattener_alloc_block_id(flattener);
                continue_block_id = cf_flattener_alloc_block_id(flattener);
                merge_block_id = cf_flattener_alloc_block_id(flattener);

                cf_flattener_emit_unconditional_branch(flattener, loop_header_block_id);
                cf_flattener_emit_label(flattener, loop_header_block_id);
                cf_flattener_emit_branch(flattener, merge_block_id, continue_block_id,
                        NULL, loop_body_block_id, 0, 0);

                cf_flattener_emit_label(flattener, loop_body_block_id);

                cf_info->u.loop.header_block_id = loop_header_block_id;
                cf_info->u.loop.continue_block_id = continue_block_id;
                cf_info->u.loop.merge_block_id = merge_block_id;
                cf_info->current_block = VKD3D_BLOCK_LOOP;
                cf_info->inside_block = true;

                cf_flattener_create_block_name(flattener, loop_header_block_id, "loop%u_header", flattener->loop_id);
                cf_flattener_create_block_name(flattener, loop_body_block_id, "loop%u_body", flattener->loop_id);
                cf_flattener_create_block_name(flattener, continue_block_id, "loop%u_continue", flattener->loop_id);
                cf_flattener_create_block_name(flattener, merge_block_id, "loop%u_merge", flattener->loop_id);
                ++flattener->loop_id;
                break;

            case VSIR_OP_ENDLOOP:
                if (cf_info->inside_block)
                    cf_flattener_emit_unconditional_branch(flattener, cf_info->u.loop.continue_block_id);

                cf_flattener_emit_label(flattener, cf_info->u.loop.continue_block_id);
                cf_flattener_emit_unconditional_branch(flattener, cf_info->u.loop.header_block_id);
                cf_flattener_emit_label(flattener, cf_info->u.loop.merge_block_id);

                cf_flattener_pop_control_flow_level(flattener);
                break;

            case VSIR_OP_SWITCH:
                if (!(cf_info = cf_flattener_push_control_flow_level(flattener)))
                    return VKD3D_ERROR_OUT_OF_MEMORY;

                merge_block_id = cf_flattener_alloc_block_id(flattener);

                cf_info->u.switch_.condition = src;

                if (!(dst_ins = shader_instruction_array_append(&flattener->instructions)))
                    return VKD3D_ERROR_OUT_OF_MEMORY;
                vsir_instruction_init(dst_ins, &instruction->location, VSIR_OP_SWITCH_MONOLITHIC);

                cf_info->u.switch_.ins_it = vsir_program_iterator(&flattener->instructions);
                vsir_program_iterator_tail(&cf_info->u.switch_.ins_it);

                cf_info->u.switch_.id = flattener->switch_id;
                cf_info->u.switch_.merge_block_id = merge_block_id;
                cf_info->u.switch_.cases = NULL;
                cf_info->u.switch_.cases_size = 0;
                cf_info->u.switch_.cases_count = 0;
                cf_info->u.switch_.default_block_id = 0;
                cf_info->inside_block = false;
                cf_info->current_block = VKD3D_BLOCK_SWITCH;

                cf_flattener_create_block_name(flattener, merge_block_id, "switch%u_merge", flattener->switch_id);
                ++flattener->switch_id;

                if (!vkd3d_array_reserve((void **)&cf_info->u.switch_.cases, &cf_info->u.switch_.cases_size,
                        10, sizeof(*cf_info->u.switch_.cases)))
                    return VKD3D_ERROR_OUT_OF_MEMORY;

                break;

            case VSIR_OP_ENDSWITCH:
            {
                unsigned int j;

                if (!cf_info->u.switch_.default_block_id)
                    cf_info->u.switch_.default_block_id = cf_info->u.switch_.merge_block_id;

                cf_flattener_emit_label(flattener, cf_info->u.switch_.merge_block_id);

                /* The SWITCH instruction is completed when the endswitch
                 * instruction is processed because we do not know the number
                 * of case statements or the default block id in advance.*/
                /* NOTE: This relies on iterators not being invalidated
                 * when new instructions are appended to the
                 * vkd3d_shader_instruction_array. */
                dst_ins = vsir_program_iterator_current(&cf_info->u.switch_.ins_it);
                if (!(src = instruction_src_params_alloc(dst_ins,
                        cf_info->u.switch_.cases_count * 2 + 3, flattener)))
                {
                    vkd3d_free(cf_info->u.switch_.cases);
                    return VKD3D_ERROR_OUT_OF_MEMORY;
                }
                src[0] = *cf_info->u.switch_.condition;
                vsir_src_operand_init_label(&src[1], cf_info->u.switch_.default_block_id);
                vsir_src_operand_init_label(&src[2], cf_info->u.switch_.merge_block_id);
                for (j = 0; j < cf_info->u.switch_.cases_count; ++j)
                {
                    unsigned int index = j * 2 + 3;
                    vsir_src_operand_init(&src[index], VSIR_REGISTER_IMMCONST, VSIR_DATA_U32, 0);
                    src[index].reg.u.immconst_u32[0] = cf_info->u.switch_.cases[j].value;
                    vsir_src_operand_init_label(&src[index + 1], cf_info->u.switch_.cases[j].block_id);
                }
                vkd3d_free(cf_info->u.switch_.cases);

                cf_flattener_pop_control_flow_level(flattener);
                break;
            }

            case VSIR_OP_CASE:
            {
                unsigned int label_id, value;

                if (src->swizzle != VKD3D_SHADER_SWIZZLE(X, X, X, X))
                {
                    vkd3d_shader_error(message_context, &instruction->location,
                            VKD3D_SHADER_ERROR_VSIR_INVALID_SWIZZLE,
                            "The swizzle for a switch case value is not scalar X.");
                    cf_flattener_set_error(flattener, VKD3D_ERROR_INVALID_SHADER);
                }
                value = *src->reg.u.immconst_u32;

                if (!vkd3d_array_reserve((void **)&cf_info->u.switch_.cases, &cf_info->u.switch_.cases_size,
                        cf_info->u.switch_.cases_count + 1, sizeof(*cf_info->u.switch_.cases)))
                    return VKD3D_ERROR_OUT_OF_MEMORY;

                label_id = cf_flattener_alloc_block_id(flattener);
                if (cf_info->inside_block) /* fall-through */
                    cf_flattener_emit_unconditional_branch(flattener, label_id);

                cf_info->u.switch_.cases[cf_info->u.switch_.cases_count].value = value;
                cf_info->u.switch_.cases[cf_info->u.switch_.cases_count].block_id = label_id;
                ++cf_info->u.switch_.cases_count;

                cf_flattener_emit_label(flattener, label_id);
                cf_flattener_create_block_name(flattener, label_id, "switch%u_case%u", cf_info->u.switch_.id, value);
                cf_info->inside_block = true;
                break;
            }

            case VSIR_OP_DEFAULT:
                cf_info->u.switch_.default_block_id = cf_flattener_alloc_block_id(flattener);
                if (cf_info->inside_block) /* fall-through */
                    cf_flattener_emit_unconditional_branch(flattener, cf_info->u.switch_.default_block_id);

                cf_flattener_emit_label(flattener, cf_info->u.switch_.default_block_id);

                cf_flattener_create_block_name(flattener, cf_info->u.switch_.default_block_id,
                        "switch%u_default", cf_info->u.switch_.id);
                cf_info->inside_block = true;
                break;

            case VSIR_OP_BREAK:
            {
                struct cf_flattener_info *breakable_cf_info;

                if (!(breakable_cf_info = cf_flattener_find_innermost_breakable_cf_construct(flattener)))
                {
                    FIXME("Unhandled break instruction.\n");
                    return VKD3D_ERROR_INVALID_SHADER;
                }

                if (breakable_cf_info->current_block == VKD3D_BLOCK_LOOP)
                {
                    cf_flattener_emit_unconditional_branch(flattener, breakable_cf_info->u.loop.merge_block_id);
                }
                else if (breakable_cf_info->current_block == VKD3D_BLOCK_SWITCH)
                {
                    cf_flattener_emit_unconditional_branch(flattener, breakable_cf_info->u.switch_.merge_block_id);
                }

                cf_info->inside_block = false;
                break;
            }

            case VSIR_OP_BREAKP:
            {
                struct cf_flattener_info *loop_cf_info;

                if (!(loop_cf_info = cf_flattener_find_innermost_loop(flattener)))
                {
                    ERR("Invalid 'breakc' instruction outside loop.\n");
                    return VKD3D_ERROR_INVALID_SHADER;
                }

                cf_flattener_emit_conditional_branch_and_merge(flattener,
                        src, loop_cf_info->u.loop.merge_block_id, instruction->flags);
                break;
            }

            case VSIR_OP_CONTINUE:
            {
                struct cf_flattener_info *loop_cf_info;

                if (!(loop_cf_info = cf_flattener_find_innermost_loop(flattener)))
                {
                    ERR("Invalid 'continue' instruction outside loop.\n");
                    return VKD3D_ERROR_INVALID_SHADER;
                }

                cf_flattener_emit_unconditional_branch(flattener, loop_cf_info->u.loop.continue_block_id);

                cf_info->inside_block = false;
                break;
            }

            case VSIR_OP_CONTINUEP:
            {
                struct cf_flattener_info *loop_cf_info;

                if (!(loop_cf_info = cf_flattener_find_innermost_loop(flattener)))
                {
                    ERR("Invalid 'continuec' instruction outside loop.\n");
                    return VKD3D_ERROR_INVALID_SHADER;
                }

                cf_flattener_emit_conditional_branch_and_merge(flattener,
                        src, loop_cf_info->u.loop.continue_block_id, instruction->flags);
                break;
            }

            case VSIR_OP_RET:
                if (!cf_flattener_copy_instruction(flattener, instruction))
                    return VKD3D_ERROR_OUT_OF_MEMORY;

                if (cf_info)
                    cf_info->inside_block = false;
                break;

            default:
                if (!cf_flattener_copy_instruction(flattener, instruction))
                    return VKD3D_ERROR_OUT_OF_MEMORY;
                break;
        }
    }

    return flattener->status;
}

static enum vkd3d_result vsir_program_flatten_control_flow_constructs(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    struct vkd3d_shader_message_context *message_context = ctx->message_context;
    struct cf_flattener flattener = {.program = program};
    enum vkd3d_result result;

    VKD3D_ASSERT(program->cf_type == VSIR_CF_STRUCTURED);

    shader_instruction_array_init(&flattener.instructions, 0);

    if ((result = cf_flattener_iterate_instruction_array(&flattener, message_context)) >= 0)
    {
        vsir_program_replace_instructions(program, &flattener.instructions);
        program->block_count = flattener.block_id;
        program->cf_type = VSIR_CF_BLOCKS;
    }
    else
    {
        shader_instruction_array_cleanup(&flattener.instructions);
    }

    vkd3d_free(flattener.control_flow_info);
    /* Simpler to always free these in vsir_program_cleanup(). */
    program->block_names = flattener.block_names;
    program->block_name_count = flattener.block_name_count;

    return result;
}

static unsigned int label_from_src_operand(const struct vsir_src_operand *src)
{
    VKD3D_ASSERT(src->reg.type == VSIR_REGISTER_LABEL);
    return src->reg.idx[0].offset;
}

/* A record represents replacing a jump from block `switch_label' to
 * block `target_label' with a jump from block `if_label' to block
 * `target_label'. */
struct lower_switch_to_if_ladder_block_mapping
{
    unsigned int switch_label;
    unsigned int if_label;
    unsigned int target_label;
};

static bool lower_switch_to_if_ladder_add_block_mapping(struct lower_switch_to_if_ladder_block_mapping **block_map,
        size_t *map_capacity, size_t *map_count, unsigned int switch_label, unsigned int if_label, unsigned int target_label)
{
    if (!vkd3d_array_reserve((void **)block_map, map_capacity, *map_count + 1, sizeof(**block_map)))
    {
        ERR("Failed to allocate block mapping.\n");
        return false;
    }

    (*block_map)[*map_count].switch_label = switch_label;
    (*block_map)[*map_count].if_label = if_label;
    (*block_map)[*map_count].target_label = target_label;

    *map_count += 1;

    return true;
}

static enum vkd3d_result vsir_program_lower_switch_to_selection_ladder(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    unsigned int block_count = program->block_count, ssa_count = program->ssa_count, current_label = 0, if_label;
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct lower_switch_to_if_ladder_block_mapping *block_map = NULL;
    struct vkd3d_shader_instruction_array instructions;
    struct vkd3d_shader_instruction *ins, *dst_ins;
    size_t map_capacity = 0, map_count = 0;

    VKD3D_ASSERT(program->cf_type == VSIR_CF_BLOCKS);

    if (!shader_instruction_array_init(&instructions, program->instructions.count))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    /* First subpass: convert SWITCH_MONOLITHIC instructions to
     * selection ladders, keeping a map between blocks before and
     * after the subpass. */
    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        unsigned int case_count, j, default_label;

        switch (ins->opcode)
        {
            case VSIR_OP_LABEL:
                current_label = label_from_src_operand(&ins->src[0]);
                if (!(dst_ins = shader_instruction_array_append(&instructions)))
                    goto fail;
                *dst_ins = *ins;
                continue;

            case VSIR_OP_SWITCH_MONOLITHIC:
                break;

            default:
                if (!(dst_ins = shader_instruction_array_append(&instructions)))
                    goto fail;
                *dst_ins = *ins;
                continue;
        }

        case_count = (ins->src_count - 3) / 2;
        default_label = label_from_src_operand(&ins->src[1]);

        /* In principle we can have a switch with no cases, and we
         * just have to jump to the default label. */
        if (case_count == 0)
        {
            if (!(dst_ins = shader_instruction_array_append(&instructions)))
                goto fail;

            if (!vsir_instruction_init_with_params(program, dst_ins, &ins->location, VSIR_OP_BRANCH, 0, 1))
            {
                vkd3d_shader_instruction_make_nop(dst_ins);
                goto fail;
            }
            vsir_src_operand_init_label(&dst_ins->src[0], default_label);
        }

        if_label = current_label;

        for (j = 0; j < case_count; ++j)
        {
            unsigned int fallthrough_label, case_label = label_from_src_operand(&ins->src[3 + 2 * j + 1]);

            if (!(dst_ins = shader_instruction_array_append(&instructions)))
                goto fail;
            if (!vsir_instruction_init_with_params(program, dst_ins, &ins->location, VSIR_OP_IEQ, 1, 2))
            {
                vkd3d_shader_instruction_make_nop(dst_ins);
                goto fail;
            }
            vsir_dst_operand_init_ssa_bool(&dst_ins->dst[0], ssa_count);
            dst_ins->src[0] = ins->src[0];
            dst_ins->src[1] = ins->src[3 + 2 * j];

            /* For all cases except the last one we fall through to
             * the following case; the last one has to jump to the
             * default label. */
            if (j == case_count - 1)
                fallthrough_label = default_label;
            else
                fallthrough_label = block_count + 1;

            if (!(dst_ins = shader_instruction_array_append(&instructions)))
                goto fail;
            if (!vsir_instruction_init_with_params(program, dst_ins, &ins->location, VSIR_OP_BRANCH, 0, 3))
            {
                vkd3d_shader_instruction_make_nop(dst_ins);
                goto fail;
            }
            vsir_src_operand_init_ssa_bool(&dst_ins->src[0], ssa_count);
            vsir_src_operand_init_label(&dst_ins->src[1], case_label);
            vsir_src_operand_init_label(&dst_ins->src[2], fallthrough_label);

            ++ssa_count;

            if (!lower_switch_to_if_ladder_add_block_mapping(&block_map, &map_capacity, &map_count,
                    current_label, if_label, case_label))
                goto fail;

            if (j == case_count - 1)
            {
                if (!lower_switch_to_if_ladder_add_block_mapping(&block_map, &map_capacity, &map_count,
                        current_label, if_label, default_label))
                    goto fail;
            }
            else
            {
                if (!(dst_ins = shader_instruction_array_append(&instructions)))
                    goto fail;
                if (!vsir_instruction_init_with_params(program, dst_ins, &ins->location, VSIR_OP_LABEL, 0, 1))
                {
                    vkd3d_shader_instruction_make_nop(dst_ins);
                    goto fail;
                }
                vsir_src_operand_init_label(&dst_ins->src[0], ++block_count);

                if_label = block_count;
            }
        }
    }

    vsir_program_replace_instructions(program, &instructions);
    vkd3d_free(block_map);
    program->block_count = block_count;
    program->ssa_count = ssa_count;

    return VKD3D_OK;

fail:
    shader_instruction_array_cleanup(&instructions);
    vkd3d_free(block_map);

    return VKD3D_ERROR_OUT_OF_MEMORY;
}

struct ssas_to_temps_alloc
{
    unsigned int *table;
    unsigned int next_temp_idx;
};

static bool ssas_to_temps_alloc_init(struct ssas_to_temps_alloc *alloc, unsigned int ssa_count, unsigned int temp_count)
{
    size_t i = ssa_count * sizeof(*alloc->table);

    if (!(alloc->table = vkd3d_malloc(i)))
    {
        ERR("Failed to allocate SSA table.\n");
        return false;
    }
    memset(alloc->table, 0xff, i);

    alloc->next_temp_idx = temp_count;
    return true;
}

/* This is idempotent: it can be safely applied more than once on the
 * same register. */
static void materialize_ssas_to_temps_process_reg(struct vsir_program *program,
        struct ssas_to_temps_alloc *alloc, struct vsir_operand *reg)
{
    unsigned int i;

    if (reg->type == VSIR_REGISTER_SSA && alloc->table[reg->idx[0].offset] != UINT_MAX)
    {
        reg->type = VSIR_REGISTER_TEMP;
        reg->idx[0].offset = alloc->table[reg->idx[0].offset];
    }

    for (i = 0; i < reg->idx_count; ++i)
        if (reg->idx[i].rel_addr)
            materialize_ssas_to_temps_process_reg(program, alloc, &reg->idx[i].rel_addr->reg);
}

struct ssas_to_temps_block_info
{
    struct phi_incoming_to_temp
    {
        struct vsir_src_operand *src;
        struct vsir_dst_operand *dst;
    } *incomings;
    size_t incoming_capacity;
    size_t incoming_count;
};

static void ssas_to_temps_block_info_cleanup(struct ssas_to_temps_block_info *block_info,
        size_t count)
{
    size_t i;

    for (i = 0; i < count; ++i)
        vkd3d_free(block_info[i].incomings);

    vkd3d_free(block_info);
}

/* WINESKIN: Each PHI gets a temp that only the ends of its predecessors write, and becomes a MOV from that temp to
 * its SSA register where it stands. All other instructions keep reading SSA registers, the MOVs at the ends of blocks
 * and the branches after them included, so that no value is overwritten before its last use: not where PHIs of one
 * block exchange their values, not where a branch tests the result of a PHI, and not where that result is used after
 * the loop. */
static enum vkd3d_result vsir_program_materialise_phi_ssas_to_temps_in_function(
        struct vsir_program *program, struct vsir_program_iterator *it)
{
    struct ssas_to_temps_block_info *info, *block_info = NULL;
    struct vsir_program_iterator it_begin = *it;
    struct ssas_to_temps_alloc alloc = {0};
    struct vkd3d_shader_instruction *ins;
    unsigned int current_label = 0;
    size_t phi_count;

    VKD3D_ASSERT(program->cf_type == VSIR_CF_BLOCKS);

    if (!(block_info = vkd3d_calloc(program->block_count, sizeof(*block_info))))
    {
        ERR("Failed to allocate block info array.\n");
        goto fail;
    }

    if (!ssas_to_temps_alloc_init(&alloc, program->ssa_count, program->temp_count))
        goto fail;

    phi_count = 0;
    for (ins = vsir_program_iterator_current(it); ins; ins = vsir_program_iterator_next(it))
    {
        unsigned int j, temp_idx;
        bool finish = false;

        /* Only phi src/dst SSA values need be converted here. Structurisation may
         * introduce new cases of undominated SSA use, which will be handled later. */
        switch (ins->opcode)
        {
            case VSIR_OP_PHI:
                break;

            case VSIR_OP_HS_CONTROL_POINT_PHASE:
            case VSIR_OP_HS_FORK_PHASE:
            case VSIR_OP_HS_JOIN_PHASE:
                finish = true;
                break;

            default:
                continue;
        }

        if (finish)
            break;

        ++phi_count;

        temp_idx = alloc.next_temp_idx++;

        for (j = 0; j < ins->src_count; j += 2)
        {
            struct phi_incoming_to_temp *incoming;
            unsigned int label;

            label = label_from_src_operand(&ins->src[j + 1]);
            VKD3D_ASSERT(label);

            info = &block_info[label - 1];

            if (!(vkd3d_array_reserve((void **)&info->incomings, &info->incoming_capacity, info->incoming_count + 1,
                    sizeof(*info->incomings))))
                goto fail;

            incoming = &info->incomings[info->incoming_count++];
            incoming->src = &ins->src[j];
            incoming->dst = ins->dst;

            alloc.table[ins->dst->reg.idx[0].offset] = temp_idx;
        }
    }

    if (!phi_count)
        goto done;

    *it = it_begin;

    for (ins = vsir_program_iterator_current(it); ins; ins = vsir_program_iterator_next(it))
    {
        struct vkd3d_shader_instruction *mov_ins;
        struct vkd3d_shader_location loc;
        struct vsir_src_operand *temp;
        unsigned int temp_idx;
        bool finish = false;
        size_t j;

        switch (ins->opcode)
        {
            case VSIR_OP_LABEL:
                current_label = label_from_src_operand(&ins->src[0]);
                break;

            case VSIR_OP_BRANCH:
            case VSIR_OP_SWITCH_MONOLITHIC:
                info = &block_info[current_label - 1];

                loc = ins->location;
                if (!(mov_ins = vsir_program_iterator_insert_before_and_move(it, info->incoming_count)))
                    goto fail;
                VKD3D_ASSERT(mov_ins);

                for (j = 0; j < info->incoming_count; ++j)
                {
                    struct phi_incoming_to_temp *incoming = &info->incomings[j];

                    if (!vsir_instruction_init_with_params(program, mov_ins, &loc, VSIR_OP_MOV, 1, 0))
                    {
                        vkd3d_shader_instruction_make_nop(mov_ins);
                        goto fail;
                    }
                    *mov_ins->dst = *incoming->dst;
                    mov_ins->dst->reg.type = VSIR_REGISTER_TEMP;
                    mov_ins->dst->reg.idx[0].offset = alloc.table[incoming->dst->reg.idx[0].offset];
                    mov_ins->src = incoming->src;
                    mov_ins->src_count = 1;

                    mov_ins = vsir_program_iterator_next(it);
                }
                break;

            case VSIR_OP_PHI:
                if ((temp_idx = alloc.table[ins->dst->reg.idx[0].offset]) == UINT_MAX)
                {
                    vkd3d_shader_instruction_make_nop(ins);
                    break;
                }
                if (!(temp = vsir_program_get_src_operands(program, 1)))
                    goto fail;
                vsir_src_operand_init(temp, VSIR_REGISTER_TEMP, ins->dst->reg.data_type, 1);
                temp->reg.idx[0].offset = temp_idx;
                temp->reg.dimension = ins->dst->reg.dimension;
                temp->swizzle = ins->dst->reg.dimension == VSIR_DIMENSION_VEC4
                        ? VKD3D_SHADER_NO_SWIZZLE : VKD3D_SHADER_SWIZZLE(X, X, X, X);
                ins->opcode = VSIR_OP_MOV;
                ins->src = temp;
                ins->src_count = 1;
                break;

            case VSIR_OP_HS_CONTROL_POINT_PHASE:
            case VSIR_OP_HS_FORK_PHASE:
            case VSIR_OP_HS_JOIN_PHASE:
                finish = true;
                break;

            default:
                break;
        }

        if (finish)
            break;
    }

    program->temp_count = alloc.next_temp_idx;
done:
    ssas_to_temps_block_info_cleanup(block_info, program->block_count);
    vkd3d_free(alloc.table);

    return VKD3D_OK;

fail:
    ssas_to_temps_block_info_cleanup(block_info, program->block_count);
    vkd3d_free(alloc.table);

    return VKD3D_ERROR_OUT_OF_MEMORY;
}

static enum vkd3d_result vsir_program_materialise_phi_ssas_to_temps(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct vkd3d_shader_instruction *ins;
    enum vkd3d_result ret;

    VKD3D_ASSERT(program->cf_type == VSIR_CF_BLOCKS);

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_current(&it))
    {
        switch (ins->opcode)
        {
            case VSIR_OP_LABEL:
                VKD3D_ASSERT(program->shader_version.type != VKD3D_SHADER_TYPE_HULL);
                TRACE("Materializing undominated SSAs in a non-hull shader.\n");
                if ((ret = vsir_program_materialise_phi_ssas_to_temps_in_function(program, &it)) < 0)
                    return ret;
                break;

            case VSIR_OP_HS_CONTROL_POINT_PHASE:
            case VSIR_OP_HS_FORK_PHASE:
            case VSIR_OP_HS_JOIN_PHASE:
                VKD3D_ASSERT(program->shader_version.type == VKD3D_SHADER_TYPE_HULL);
                TRACE("Materializing undominated SSAs in phase %u of a hull shader.\n", ins->opcode);
                vsir_program_iterator_next(&it);
                if ((ret = vsir_program_materialise_phi_ssas_to_temps_in_function(program, &it)) < 0)
                    return ret;
                break;

            default:
                vsir_program_iterator_next(&it);
                break;
        }
    }

    return VKD3D_OK;
}

struct vsir_block_list
{
    struct vsir_block **blocks;
    size_t count, capacity;
};

static void vsir_block_list_init(struct vsir_block_list *list)
{
    *list = (struct vsir_block_list){0};
}

static void vsir_block_list_cleanup(struct vsir_block_list *list)
{
    vkd3d_free(list->blocks);
}

static enum vkd3d_result vsir_block_list_add_checked(struct vsir_block_list *list, struct vsir_block *block)
{
    if (!vkd3d_array_reserve((void **)&list->blocks, &list->capacity, list->count + 1, sizeof(*list->blocks)))
    {
        ERR("Cannot extend block list.\n");
        return VKD3D_ERROR_OUT_OF_MEMORY;
    }

    list->blocks[list->count++] = block;

    return VKD3D_OK;
}

static enum vkd3d_result vsir_block_list_add(struct vsir_block_list *list, struct vsir_block *block)
{
    size_t i;

    for (i = 0; i < list->count; ++i)
        if (block == list->blocks[i])
            return VKD3D_FALSE;

    return vsir_block_list_add_checked(list, block);
}

/* It is guaranteed that the relative order is kept. */
static void vsir_block_list_remove_index(struct vsir_block_list *list, size_t idx)
{
    --list->count;
    memmove(&list->blocks[idx], &list->blocks[idx + 1], (list->count - idx) * sizeof(*list->blocks));
}

struct vsir_block
{
    unsigned int label, order_pos;
    /* `begin' points to the instruction immediately following the
     * LABEL that introduces the block. `end' points to the terminator
     * instruction (either BRANCH or RET). They can coincide, meaning
     * that the block is empty. */
    struct vsir_program_iterator begin, end;
    struct vsir_block_list predecessors, successors;
    uint32_t *dominates;
};

static enum vkd3d_result vsir_block_init(struct vsir_block *block, unsigned int label, size_t block_count)
{
    size_t byte_count;

    if (block_count > SIZE_MAX - (sizeof(*block->dominates) * CHAR_BIT - 1))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    byte_count = VKD3D_BITMAP_SIZE(block_count) * sizeof(*block->dominates);

    VKD3D_ASSERT(label);
    memset(block, 0, sizeof(*block));
    block->label = label;
    vsir_block_list_init(&block->predecessors);
    vsir_block_list_init(&block->successors);

    if (!(block->dominates = vkd3d_malloc(byte_count)))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    memset(block->dominates, 0xff, byte_count);

    return VKD3D_OK;
}

static void vsir_block_cleanup(struct vsir_block *block)
{
    if (block->label == 0)
        return;
    vsir_block_list_cleanup(&block->predecessors);
    vsir_block_list_cleanup(&block->successors);
    vkd3d_free(block->dominates);
}

static int block_compare(const void *ptr1, const void *ptr2)
{
    const struct vsir_block *block1 = *(const struct vsir_block **)ptr1;
    const struct vsir_block *block2 = *(const struct vsir_block **)ptr2;

    return vkd3d_u32_compare(block1->label, block2->label);
}

static void vsir_block_list_sort(struct vsir_block_list *list)
{
    qsort(list->blocks, list->count, sizeof(*list->blocks), block_compare);
}

static bool vsir_block_list_search(struct vsir_block_list *list, struct vsir_block *block)
{
    return !!bsearch(&block, list->blocks, list->count, sizeof(*list->blocks), block_compare);
}

struct vsir_cfg_structure_list
{
    struct vsir_cfg_structure *structures;
    size_t count, capacity;
    unsigned int end;
};

struct vsir_cfg_structure
{
    enum vsir_cfg_structure_type
    {
        /* Execute a block of the original VSIR program. */
        STRUCTURE_TYPE_BLOCK,
        /* Execute a loop, which is identified by an index. */
        STRUCTURE_TYPE_LOOP,
        /* Execute a selection construct. */
        STRUCTURE_TYPE_SELECTION,
        /* Execute a `return' or a (possibly) multilevel `break' or
         * `continue', targeting a loop by its index. If `condition'
         * is non-NULL, then the jump is conditional (this is
         * currently not allowed for `return'). */
        STRUCTURE_TYPE_JUMP,
    } type;
    union
    {
        struct vsir_block *block;
        struct vsir_cfg_structure_loop
        {
            struct vsir_cfg_structure_list body;
            unsigned idx;
            bool needs_trampoline;
            struct vsir_cfg_structure *outer_loop;
        } loop;
        struct vsir_cfg_structure_selection
        {
            struct vsir_src_operand *condition;
            struct vsir_cfg_structure_list if_body;
            struct vsir_cfg_structure_list else_body;
            bool invert_condition;
        } selection;
        struct vsir_cfg_structure_jump
        {
            enum vsir_cfg_jump_type
            {
                /* NONE is available as an intermediate value, but it
                 * is not allowed in valid structured programs. */
                JUMP_NONE,
                JUMP_BREAK,
                JUMP_CONTINUE,
                JUMP_RET,
            } type;
            unsigned int target;
            struct vsir_src_operand *condition;
            bool invert_condition;
            bool needs_launcher;
        } jump;
    } u;
};

static void vsir_cfg_structure_init(struct vsir_cfg_structure *structure, enum vsir_cfg_structure_type type);
static void vsir_cfg_structure_cleanup(struct vsir_cfg_structure *structure);

static void vsir_cfg_structure_list_cleanup(struct vsir_cfg_structure_list *list)
{
    unsigned int i;

    for (i = 0; i < list->count; ++i)
        vsir_cfg_structure_cleanup(&list->structures[i]);
    vkd3d_free(list->structures);
}

static struct vsir_cfg_structure *vsir_cfg_structure_list_append(struct vsir_cfg_structure_list *list,
        enum vsir_cfg_structure_type type)
{
    struct vsir_cfg_structure *ret;

    if (!vkd3d_array_reserve((void **)&list->structures, &list->capacity, list->count + 1,
            sizeof(*list->structures)))
        return NULL;

    ret = &list->structures[list->count++];

    vsir_cfg_structure_init(ret, type);

    return ret;
}

static enum vkd3d_result vsir_cfg_structure_list_append_from_region(struct vsir_cfg_structure_list *list,
        struct vsir_cfg_structure *begin, size_t size)
{
    if (!vkd3d_array_reserve((void **)&list->structures, &list->capacity, list->count + size,
            sizeof(*list->structures)))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    if (size)
        memcpy(&list->structures[list->count], begin, size * sizeof(*begin));

    list->count += size;

    return VKD3D_OK;
}

static void vsir_cfg_structure_init(struct vsir_cfg_structure *structure, enum vsir_cfg_structure_type type)
{
    memset(structure, 0, sizeof(*structure));
    structure->type = type;
}

static void vsir_cfg_structure_cleanup(struct vsir_cfg_structure *structure)
{
    switch (structure->type)
    {
        case STRUCTURE_TYPE_LOOP:
            vsir_cfg_structure_list_cleanup(&structure->u.loop.body);
            break;

        case STRUCTURE_TYPE_SELECTION:
            vsir_cfg_structure_list_cleanup(&structure->u.selection.if_body);
            vsir_cfg_structure_list_cleanup(&structure->u.selection.else_body);
            break;

        default:
            break;
    }
}

struct vsir_cfg_emit_target
{
    struct vkd3d_shader_instruction_array instructions;

    unsigned int jump_target_temp_idx;
    unsigned int temp_count;
};

struct vsir_cfg
{
    struct vkd3d_shader_message_context *message_context;
    struct vsir_program *program;
    struct vsir_program_iterator function_begin;
    struct vsir_program_iterator function_end;
    struct vsir_block *blocks;
    struct vsir_block *entry;
    size_t block_count;
    struct vkd3d_string_buffer debug_buffer;

    struct vsir_block_list *loops;
    size_t loops_count, loops_capacity;
    size_t *loops_by_header;

    struct vsir_block_list order;
    struct cfg_loop_interval
    {
        /* `begin' is the position of the first block of the loop in
         * the topological sort; `end' is the position of the first
         * block after the loop. In other words, `begin' is where a
         * `continue' instruction would jump and `end' is where a
         * `break' instruction would jump. */
        unsigned int begin, end;
        /* Each loop interval can be natural or synthetic. Natural
         * intervals are added to represent loops given by CFG back
         * edges. Synthetic intervals do not correspond to loops in
         * the input CFG, but are added to leverage their `break'
         * instruction in order to execute forward edges.
         *
         * For a synthetic loop interval it's not really important
         * which one is the `begin' block, since we don't need to
         * execute `continue' for them. So we have some leeway for
         * moving it provided that these conditions are met: 1. the
         * interval must contain all `break' instructions that target
         * it, which in practice means that `begin' can be moved
         * backward and not forward; 2. intervals must remain properly
         * nested (for each pair of intervals, either one contains the
         * other or they are disjoint).
         *
         * Subject to these conditions, we try to reuse the same loop
         * as much as possible (if many forward edges target the same
         * block), but we still try to keep `begin' as forward as
         * possible, to keep the loop scope as small as possible. */
        bool synthetic;
        /* The number of jump instructions (both conditional and
         * unconditional) that target this loop. */
        unsigned int target_count;
    } *loop_intervals;
    size_t loop_interval_count, loop_interval_capacity;

    struct vsir_cfg_structure_list structured_program;

    struct vsir_cfg_emit_target *target;
};

static void vsir_cfg_cleanup(struct vsir_cfg *cfg)
{
    size_t i;

    for (i = 0; i < cfg->block_count; ++i)
        vsir_block_cleanup(&cfg->blocks[i]);

    for (i = 0; i < cfg->loops_count; ++i)
        vsir_block_list_cleanup(&cfg->loops[i]);

    vsir_block_list_cleanup(&cfg->order);

    vsir_cfg_structure_list_cleanup(&cfg->structured_program);

    vkd3d_free(cfg->blocks);
    vkd3d_free(cfg->loops);
    vkd3d_free(cfg->loops_by_header);
    vkd3d_free(cfg->loop_intervals);

    if (TRACE_ON())
        vkd3d_string_buffer_cleanup(&cfg->debug_buffer);
}

static enum vkd3d_result vsir_cfg_add_loop_interval(struct vsir_cfg *cfg, unsigned int begin,
        unsigned int end, bool synthetic)
{
    struct cfg_loop_interval *interval;

    if (!vkd3d_array_reserve((void **)&cfg->loop_intervals, &cfg->loop_interval_capacity,
            cfg->loop_interval_count + 1, sizeof(*cfg->loop_intervals)))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    interval = &cfg->loop_intervals[cfg->loop_interval_count++];

    interval->begin = begin;
    interval->end = end;
    interval->synthetic = synthetic;
    interval->target_count = 0;

    return VKD3D_OK;
}

static bool vsir_block_dominates(struct vsir_block *b1, struct vsir_block *b2)
{
    return bitmap_is_set(b1->dominates, b2->label - 1);
}

static enum vkd3d_result vsir_cfg_add_edge(struct vsir_cfg *cfg,
        struct vsir_block *block, struct vsir_src_operand *successor_operand)
{
    unsigned int target = label_from_src_operand(successor_operand);
    struct vsir_block *successor = &cfg->blocks[target - 1];
    enum vkd3d_result ret;

    VKD3D_ASSERT(successor->label != 0);

    if ((ret = vsir_block_list_add(&block->successors, successor)) < 0)
        return ret;

    if ((ret = vsir_block_list_add(&successor->predecessors, block)) < 0)
        return ret;

    return VKD3D_OK;
}

static void vsir_cfg_dump_dot(struct vsir_cfg *cfg)
{
    size_t i, j;

    TRACE("digraph cfg {\n");

    for (i = 0; i < cfg->block_count; ++i)
    {
        struct vsir_block *block = &cfg->blocks[i];
        struct vkd3d_shader_instruction *end;
        const char *shape;

        if (block->label == 0)
            continue;

        end = vsir_program_iterator_current(&block->end);
        switch (end->opcode)
        {
            case VSIR_OP_RET:
                shape = "trapezium";
                break;

            case VSIR_OP_BRANCH:
                shape = vsir_operand_is_label(&end->src[0].reg) ? "ellipse" : "box";
                break;

            default:
                vkd3d_unreachable();
        }

        TRACE("  n%u [label=\"%u\", shape=\"%s\"];\n", block->label, block->label, shape);

        for (j = 0; j < block->successors.count; ++j)
            TRACE("  n%u -> n%u;\n", block->label, block->successors.blocks[j]->label);
    }

    TRACE("}\n");
}

static void vsir_cfg_structure_list_dump(struct vsir_cfg *cfg, struct vsir_cfg_structure_list *list);

static void vsir_cfg_structure_dump(struct vsir_cfg *cfg, struct vsir_cfg_structure *structure)
{
    switch (structure->type)
    {
        case STRUCTURE_TYPE_BLOCK:
            TRACE("%sblock %u\n", cfg->debug_buffer.buffer, structure->u.block->label);
            break;

        case STRUCTURE_TYPE_LOOP:
            TRACE("%s%u : loop {\n", cfg->debug_buffer.buffer, structure->u.loop.idx);

            vsir_cfg_structure_list_dump(cfg, &structure->u.loop.body);

            TRACE("%s}  # %u%s\n", cfg->debug_buffer.buffer, structure->u.loop.idx,
                    structure->u.loop.needs_trampoline ? ", tramp" : "");
            break;

        case STRUCTURE_TYPE_SELECTION:
            TRACE("%sif {\n", cfg->debug_buffer.buffer);

            vsir_cfg_structure_list_dump(cfg, &structure->u.selection.if_body);

            if (structure->u.selection.else_body.count == 0)
            {
                TRACE("%s}\n", cfg->debug_buffer.buffer);
            }
            else
            {
                TRACE("%s} else {\n", cfg->debug_buffer.buffer);

                vsir_cfg_structure_list_dump(cfg, &structure->u.selection.else_body);

                TRACE("%s}\n", cfg->debug_buffer.buffer);
            }
            break;

        case STRUCTURE_TYPE_JUMP:
        {
            const char *type_str;

            switch (structure->u.jump.type)
            {
                case JUMP_RET:
                    TRACE("%sret\n", cfg->debug_buffer.buffer);
                    return;

                case JUMP_BREAK:
                    type_str = "break";
                    break;

                case JUMP_CONTINUE:
                    type_str = "continue";
                    break;

                default:
                    vkd3d_unreachable();
            }

            TRACE("%s%s%s %u%s\n", cfg->debug_buffer.buffer, type_str,
                    structure->u.jump.condition ? "c" : "", structure->u.jump.target,
                    structure->u.jump.needs_launcher ? "  # launch" : "");
            break;
        }

        default:
            vkd3d_unreachable();
    }
}

static void vsir_cfg_structure_list_dump(struct vsir_cfg *cfg, struct vsir_cfg_structure_list *list)
{
    unsigned int i;

    vkd3d_string_buffer_printf(&cfg->debug_buffer, "  ");

    for (i = 0; i < list->count; ++i)
        vsir_cfg_structure_dump(cfg, &list->structures[i]);

    vkd3d_string_buffer_truncate(&cfg->debug_buffer, cfg->debug_buffer.content_size - 2);
}

static void vsir_cfg_dump_structured_program(struct vsir_cfg *cfg)
{
    unsigned int i;

    for (i = 0; i < cfg->structured_program.count; ++i)
        vsir_cfg_structure_dump(cfg, &cfg->structured_program.structures[i]);
}

static enum vkd3d_result vsir_cfg_init(struct vsir_cfg *cfg, struct vsir_program *program,
        struct vkd3d_shader_message_context *message_context,
        struct vsir_cfg_emit_target *target, struct vsir_program_iterator *it)
{
    struct vsir_block *current_block = NULL;
    struct vkd3d_shader_instruction *ins;
    size_t i, defined_block_count = 0;
    enum vkd3d_result ret;

    memset(cfg, 0, sizeof(*cfg));
    cfg->message_context = message_context;
    cfg->program = program;
    cfg->block_count = program->block_count;
    cfg->target = target;
    cfg->function_begin = *it;

    vsir_block_list_init(&cfg->order);

    if (!(cfg->blocks = vkd3d_calloc(cfg->block_count, sizeof(*cfg->blocks))))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    if (TRACE_ON())
        vkd3d_string_buffer_init(&cfg->debug_buffer);

    for (ins = vsir_program_iterator_current(it); ins; ins = vsir_program_iterator_next(it))
    {
        bool finish = false;

        switch (ins->opcode)
        {
            case VSIR_OP_PHI:
            case VSIR_OP_SWITCH_MONOLITHIC:
                vkd3d_unreachable();

            case VSIR_OP_LABEL:
            {
                unsigned int label = label_from_src_operand(&ins->src[0]);

                VKD3D_ASSERT(!current_block);
                VKD3D_ASSERT(label > 0);
                VKD3D_ASSERT(label <= cfg->block_count);
                current_block = &cfg->blocks[label - 1];
                VKD3D_ASSERT(current_block->label == 0);
                if ((ret = vsir_block_init(current_block, label, program->block_count)) < 0)
                    goto fail;
                current_block->begin = *it;
                vsir_program_iterator_next(&current_block->begin);
                if (!cfg->entry)
                    cfg->entry = current_block;
                if (label > defined_block_count)
                    defined_block_count = label;
                break;
            }

            case VSIR_OP_BRANCH:
            case VSIR_OP_RET:
                VKD3D_ASSERT(current_block);
                current_block->end = *it;
                current_block = NULL;
                break;

            case VSIR_OP_HS_CONTROL_POINT_PHASE:
            case VSIR_OP_HS_FORK_PHASE:
            case VSIR_OP_HS_JOIN_PHASE:
                VKD3D_ASSERT(!current_block);
                finish = true;
                break;

            default:
                break;
        }

        if (finish)
            break;
    }

    cfg->function_end = *it;
    /* program->block_count is the max in any function. Set the count for this function. */
    cfg->block_count = defined_block_count;

    for (i = 0; i < cfg->block_count; ++i)
    {
        struct vsir_block *block = &cfg->blocks[i];
        struct vkd3d_shader_instruction *end;

        if (block->label == 0)
            continue;

        end = vsir_program_iterator_current(&block->end);
        switch (end->opcode)
        {
            case VSIR_OP_RET:
                break;

            case VSIR_OP_BRANCH:
                if (vsir_operand_is_label(&end->src[0].reg))
                {
                    if ((ret = vsir_cfg_add_edge(cfg, block, &end->src[0])) < 0)
                        goto fail;
                }
                else
                {
                    if ((ret = vsir_cfg_add_edge(cfg, block, &end->src[1])) < 0)
                        goto fail;

                    if ((ret = vsir_cfg_add_edge(cfg, block, &end->src[2])) < 0)
                        goto fail;
                }
                break;

            default:
                vkd3d_unreachable();
        }
    }

    if (TRACE_ON())
        vsir_cfg_dump_dot(cfg);

    return VKD3D_OK;

fail:
    vsir_cfg_cleanup(cfg);

    return ret;
}

/* Block A dominates block B if every path from the entry point to B
 * must pass through A. Naively compute the set of blocks that are
 * dominated by `reference' by running a graph visit starting from the
 * entry point (which must be the initial value of `current') and
 * avoiding `reference'. Running this for all the blocks takes
 * quadratic time: if in the future something better is sought after,
 * the standard tool seems to be the Lengauer-Tarjan algorithm. */
static void vsir_cfg_compute_dominators_recurse(struct vsir_block *current, struct vsir_block *reference)
{
    size_t i;

    VKD3D_ASSERT(current->label != 0);

    if (current == reference)
        return;

    if (!bitmap_is_set(reference->dominates, current->label - 1))
        return;

    bitmap_clear(reference->dominates, current->label - 1);

    for (i = 0; i < current->successors.count; ++i)
        vsir_cfg_compute_dominators_recurse(current->successors.blocks[i], reference);
}

static void vsir_cfg_compute_dominators(struct vsir_cfg *cfg)
{
    size_t i, j;

    for (i = 0; i < cfg->block_count; ++i)
    {
        struct vsir_block *block = &cfg->blocks[i];

        if (block->label == 0)
            continue;

        vsir_cfg_compute_dominators_recurse(cfg->entry, block);

        if (TRACE_ON())
        {
            vkd3d_string_buffer_printf(&cfg->debug_buffer, "Block %u dominates:", block->label);
            for (j = 0; j < cfg->block_count; j++)
            {
                struct vsir_block *block2 = &cfg->blocks[j];

                if (block2->label == 0 || !vsir_block_dominates(block, block2))
                    continue;

                if (cfg->debug_buffer.content_size > 512)
                {
                    TRACE("%s...\n", cfg->debug_buffer.buffer);
                    vkd3d_string_buffer_clear(&cfg->debug_buffer);
                    vkd3d_string_buffer_printf(&cfg->debug_buffer, "Block %u dominates: ...", block->label);
                }
                vkd3d_string_buffer_printf(&cfg->debug_buffer, " %u", block2->label);
            }
            TRACE("%s\n", cfg->debug_buffer.buffer);
            vkd3d_string_buffer_clear(&cfg->debug_buffer);
        }
    }
}

/* A back edge is an edge X -> Y for which block Y dominates block
 * X. All the other edges are forward edges, and it is required that
 * the input CFG is reducible, i.e., it is acyclic once you strip away
 * the back edges.
 *
 * Each back edge X -> Y defines a loop: block X is the header block,
 * block Y is the back edge block, and the loop consists of all the
 * blocks which are dominated by the header block and have a path to
 * the back edge block that doesn't pass through the header block
 * (including the header block itself). It can be proved that all the
 * blocks in such a path (connecting a loop block to the back edge
 * block without passing through the header block) belong to the same
 * loop.
 *
 * If the input CFG is reducible its loops are properly nested (i.e.,
 * each two loops are either disjoint or one is contained in the
 * other), provided that each block has at most one incoming back
 * edge. If this condition does not hold, a synthetic block can be
 * introduced as the only back edge block for the given header block,
 * with all the previous back edge now being forward edges to the
 * synthetic block. This is not currently implemented (but it is
 * rarely found in practice anyway). */
static enum vkd3d_result vsir_cfg_scan_loop(struct vsir_block_list *loop, struct vsir_block *block,
        struct vsir_block *header)
{
    enum vkd3d_result ret;
    size_t i;

    if ((ret = vsir_block_list_add(loop, block)) < 0)
        return ret;

    if (ret == VKD3D_FALSE || block == header)
        return VKD3D_OK;

    for (i = 0; i < block->predecessors.count; ++i)
    {
        if ((ret = vsir_cfg_scan_loop(loop, block->predecessors.blocks[i], header)) < 0)
            return ret;
    }

    return VKD3D_OK;
}

static enum vkd3d_result vsir_cfg_compute_loops(struct vsir_cfg *cfg)
{
    size_t i, j, k;

    if (!(cfg->loops_by_header = vkd3d_calloc(cfg->block_count, sizeof(*cfg->loops_by_header))))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    memset(cfg->loops_by_header, 0xff, cfg->block_count * sizeof(*cfg->loops_by_header));

    for (i = 0; i < cfg->block_count; ++i)
    {
        struct vsir_block *block = &cfg->blocks[i];

        if (block->label == 0)
            continue;

        for (j = 0; j < block->successors.count; ++j)
        {
            struct vsir_block *header = block->successors.blocks[j];
            struct vsir_block_list *loop;
            enum vkd3d_result ret;

            /* Is this a back edge? */
            if (!vsir_block_dominates(header, block))
                continue;

            if (!vkd3d_array_reserve((void **)&cfg->loops, &cfg->loops_capacity, cfg->loops_count + 1, sizeof(*cfg->loops)))
                return VKD3D_ERROR_OUT_OF_MEMORY;

            loop = &cfg->loops[cfg->loops_count];
            vsir_block_list_init(loop);

            if ((ret = vsir_cfg_scan_loop(loop, block, header)) < 0)
                return ret;

            vsir_block_list_sort(loop);

            if (TRACE_ON())
            {
                vkd3d_string_buffer_printf(&cfg->debug_buffer, "Back edge %u -> %u with loop:", block->label, header->label);

                for (k = 0; k < loop->count; ++k)
                {
                    if (cfg->debug_buffer.content_size > 512)
                    {
                        TRACE("%s...\n", cfg->debug_buffer.buffer);
                        vkd3d_string_buffer_clear(&cfg->debug_buffer);
                        vkd3d_string_buffer_printf(&cfg->debug_buffer, "Back edge %u -> %u with loop: ...",
                                block->label, header->label);
                    }
                    vkd3d_string_buffer_printf(&cfg->debug_buffer, " %u", loop->blocks[k]->label);
                }

                TRACE("%s\n", cfg->debug_buffer.buffer);
                vkd3d_string_buffer_clear(&cfg->debug_buffer);
            }

            if (cfg->loops_by_header[header->label - 1] != SIZE_MAX)
            {
                struct vkd3d_shader_instruction *begin = vsir_program_iterator_current(&header->begin);

                vkd3d_shader_error(cfg->message_context, &begin->location, VKD3D_SHADER_ERROR_VSIR_NOT_IMPLEMENTED,
                        "Block %u is header to more than one loop, this is not implemented.", header->label);
                return VKD3D_ERROR_NOT_IMPLEMENTED;
            }

            cfg->loops_by_header[header->label - 1] = cfg->loops_count;

            ++cfg->loops_count;
        }
    }

    return VKD3D_OK;
}

struct vsir_cfg_node_sorter
{
    struct vsir_cfg *cfg;
    struct vsir_cfg_node_sorter_stack_item
    {
        struct vsir_block_list *loop;
        unsigned int seen_count;
        unsigned int begin;
    } *stack;
    size_t stack_count, stack_capacity;
    struct vsir_block_list available_blocks;
};

/* Topologically sort the blocks according to the forward edges. By
 * definition if the input CFG is reducible then its forward edges
 * form a DAG, so a topological sorting exists. In order to compute it
 * we keep an array with the incoming degree for each block and an
 * available list of all the blocks whose incoming degree has reached
 * zero. At each step we pick a block from the available list and
 * strip it away from the graph, updating the incoming degrees and
 * available list.
 *
 * In principle at each step we can pick whatever node we want from
 * the available list, and will get a topological sort
 * anyway. However, we use these two criteria to give to the computed
 * order additional properties:
 *
 *  1. we keep track of which loops we're into, and pick blocks
 *     belonging to the current innermost loop, so that loops are kept
 *     contiguous in the order; this can always be done when the input
 *     CFG is reducible;
 *
 *  2. subject to the requirement above, we always pick the most
 *     recently added block to the available list, because this tends
 *     to keep related blocks and require fewer control flow
 *     primitives.
 */
static enum vkd3d_result vsir_cfg_sort_nodes(struct vsir_cfg *cfg)
{
    struct vsir_cfg_node_sorter sorter = { .cfg = cfg };
    unsigned int *in_degrees = NULL;
    enum vkd3d_result ret;
    size_t i;

    if (!(in_degrees = vkd3d_calloc(cfg->block_count, sizeof(*in_degrees))))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    for (i = 0; i < cfg->block_count; ++i)
    {
        struct vsir_block *block = &cfg->blocks[i];

        if (block->label == 0)
        {
            in_degrees[i] = UINT_MAX;
            continue;
        }

        in_degrees[i] = block->predecessors.count;

        /* Do not count back edges. */
        if (cfg->loops_by_header[i] != SIZE_MAX)
        {
            VKD3D_ASSERT(in_degrees[i] > 0);
            in_degrees[i] -= 1;
        }

        if (in_degrees[i] == 0 && block != cfg->entry)
        {
            struct vkd3d_shader_instruction *begin = vsir_program_iterator_current(&block->begin);

            vkd3d_shader_error(cfg->message_context, &begin->location, VKD3D_SHADER_ERROR_VSIR_INVALID_CONTROL_FLOW,
                    "Block %u is unreachable from the entry point.", block->label);
            ret = VKD3D_ERROR_INVALID_SHADER;
            goto fail;
        }
    }

    if (in_degrees[cfg->entry->label - 1] != 0)
    {
        struct vkd3d_shader_instruction *begin = vsir_program_iterator_current(&cfg->entry->begin);

        vkd3d_shader_error(cfg->message_context, &begin->location, VKD3D_SHADER_ERROR_VSIR_INVALID_CONTROL_FLOW,
                "The entry point block has %u incoming forward edges.", in_degrees[cfg->entry->label - 1]);
        ret = VKD3D_ERROR_INVALID_SHADER;
        goto fail;
    }

    vsir_block_list_init(&sorter.available_blocks);

    if ((ret = vsir_block_list_add_checked(&sorter.available_blocks, cfg->entry)) < 0)
        goto fail;

    while (sorter.available_blocks.count != 0)
    {
        struct vsir_cfg_node_sorter_stack_item *inner_stack_item = NULL;
        struct vsir_block *block;
        size_t new_seen_count;

        if (sorter.stack_count != 0)
            inner_stack_item = &sorter.stack[sorter.stack_count - 1];

        for (i = sorter.available_blocks.count - 1; ; --i)
        {
            if (i == SIZE_MAX)
            {
                ERR("Couldn't find any viable next block, is the input CFG reducible?\n");
                ret = VKD3D_ERROR_INVALID_SHADER;
                goto fail;
            }

            block = sorter.available_blocks.blocks[i];

            if (!inner_stack_item || vsir_block_list_search(inner_stack_item->loop, block))
                break;
        }

        /* If the node is a loop header, open the loop. */
        if (sorter.cfg->loops_by_header[block->label - 1] != SIZE_MAX)
        {
            struct vsir_block_list *loop = &sorter.cfg->loops[sorter.cfg->loops_by_header[block->label - 1]];

            if (loop)
            {
                if (!vkd3d_array_reserve((void **)&sorter.stack, &sorter.stack_capacity,
                        sorter.stack_count + 1, sizeof(*sorter.stack)))
                    return VKD3D_ERROR_OUT_OF_MEMORY;

                inner_stack_item = &sorter.stack[sorter.stack_count++];
                inner_stack_item->loop = loop;
                inner_stack_item->seen_count = 0;
                inner_stack_item->begin = sorter.cfg->order.count;
            }
        }

        vsir_block_list_remove_index(&sorter.available_blocks, i);
        block->order_pos = cfg->order.count;
        if ((ret = vsir_block_list_add_checked(&cfg->order, block)) < 0)
            goto fail;

        /* Close loops: since each loop is a strict subset of any
         * outer loop, we just need to track how many blocks we've
         * seen; when I close a loop I mark the same number of seen
         * blocks for the next outer loop. */
        new_seen_count = 1;
        while (sorter.stack_count != 0)
        {
            inner_stack_item = &sorter.stack[sorter.stack_count - 1];

            inner_stack_item->seen_count += new_seen_count;

            VKD3D_ASSERT(inner_stack_item->seen_count <= inner_stack_item->loop->count);
            if (inner_stack_item->seen_count != inner_stack_item->loop->count)
                break;

            if ((ret = vsir_cfg_add_loop_interval(cfg, inner_stack_item->begin,
                    cfg->order.count, false)) < 0)
                goto fail;

            new_seen_count = inner_stack_item->loop->count;
            --sorter.stack_count;
        }

        /* Remove (forward) edges and make new nodes available. */
        for (i = 0; i < block->successors.count; ++i)
        {
            struct vsir_block *successor = block->successors.blocks[i];

            if (vsir_block_dominates(successor, block))
                continue;

            VKD3D_ASSERT(in_degrees[successor->label - 1] > 0);
            --in_degrees[successor->label - 1];

            if (in_degrees[successor->label - 1] == 0)
            {
                if ((ret = vsir_block_list_add_checked(&sorter.available_blocks, successor)) < 0)
                    goto fail;
            }
        }
    }

    if (cfg->order.count != cfg->block_count)
    {
        struct vkd3d_shader_instruction *begin = vsir_program_iterator_current(&cfg->entry->begin);

        /* There is a cycle of forward edges. */
        vkd3d_shader_error(cfg->message_context, &begin->location, VKD3D_SHADER_ERROR_VSIR_INVALID_CONTROL_FLOW,
                "The control flow graph is not reducible.");
        ret = VKD3D_ERROR_INVALID_SHADER;
        goto fail;
    }

    VKD3D_ASSERT(sorter.stack_count == 0);

    vkd3d_free(in_degrees);
    vkd3d_free(sorter.stack);
    vsir_block_list_cleanup(&sorter.available_blocks);

    if (TRACE_ON())
    {
        vkd3d_string_buffer_printf(&cfg->debug_buffer, "Block order:");

        for (i = 0; i < cfg->order.count; ++i)
        {
            if (cfg->debug_buffer.content_size > 512)
            {
                TRACE("%s...\n", cfg->debug_buffer.buffer);
                vkd3d_string_buffer_clear(&cfg->debug_buffer);
                vkd3d_string_buffer_printf(&cfg->debug_buffer, "Block order: ...");
            }
            vkd3d_string_buffer_printf(&cfg->debug_buffer, " %u", cfg->order.blocks[i]->label);
        }

        TRACE("%s\n", cfg->debug_buffer.buffer);
        vkd3d_string_buffer_clear(&cfg->debug_buffer);
    }

    return VKD3D_OK;

fail:
    vkd3d_free(in_degrees);
    vkd3d_free(sorter.stack);
    vsir_block_list_cleanup(&sorter.available_blocks);

    return ret;
}

/* Sort loop intervals first by ascending begin time and then by
 * descending end time, so that inner intervals appear after outer
 * ones and disjoint intervals appear in their proper order. */
static int compare_loop_intervals(const void *ptr1, const void *ptr2)
{
    const struct cfg_loop_interval *interval1 = ptr1;
    const struct cfg_loop_interval *interval2 = ptr2;

    if (interval1->begin != interval2->begin)
        return vkd3d_u32_compare(interval1->begin, interval2->begin);

    return -vkd3d_u32_compare(interval1->end, interval2->end);
}

static enum vkd3d_result vsir_cfg_generate_synthetic_loop_intervals(struct vsir_cfg *cfg)
{
    enum vkd3d_result ret;
    size_t i, j, k;

    for (i = 0; i < cfg->block_count; ++i)
    {
        struct vsir_block *block = &cfg->blocks[i];

        if (block->label == 0)
            continue;

        for (j = 0; j < block->successors.count; ++j)
        {
            struct vsir_block *successor = block->successors.blocks[j];
            struct cfg_loop_interval *extend = NULL;
            unsigned int begin;
            enum
            {
                ACTION_DO_NOTHING,
                ACTION_CREATE_NEW,
                ACTION_EXTEND,
            } action = ACTION_CREATE_NEW;

            /* We've already constructed loop intervals for the back
             * edges, there's nothing more to do. */
            if (vsir_block_dominates(successor, block))
                continue;

            VKD3D_ASSERT(block->order_pos < successor->order_pos);

            /* Jumping from a block to the following one is always
             * possible, so nothing to do. */
            if (block->order_pos + 1 == successor->order_pos)
                continue;

            /* Let's look for a loop interval that already breaks at
             * `successor' and either contains or can be extended to
             * contain `block'. */
            for (k = 0; k < cfg->loop_interval_count; ++k)
            {
                struct cfg_loop_interval *interval = &cfg->loop_intervals[k];

                if (interval->end != successor->order_pos)
                    continue;

                if (interval->begin <= block->order_pos)
                {
                    action = ACTION_DO_NOTHING;
                    break;
                }

                if (interval->synthetic)
                {
                    action = ACTION_EXTEND;
                    extend = interval;
                    break;
                }
            }

            if (action == ACTION_DO_NOTHING)
                continue;

            /* Ok, we have to decide where the new or replacing
             * interval has to begin. These are the rules: 1. it must
             * begin before `block'; 2. intervals must be properly
             * nested; 3. the new interval should begin as late as
             * possible, to limit control flow depth and extension. */
            begin = block->order_pos;

            /* Our candidate interval is always [begin,
             * successor->order_pos), and we move `begin' backward
             * until the candidate interval contains all the intervals
             * whose endpoint lies in the candidate interval
             * itself. */
            for (k = 0; k < cfg->loop_interval_count; ++k)
            {
                struct cfg_loop_interval *interval = &cfg->loop_intervals[k];

                if (begin < interval->end && interval->end < successor->order_pos)
                    begin = min(begin, interval->begin);
            }

            /* New we have to care about the intervals whose begin
             * point lies in the candidate interval. We cannot move
             * the candidate interval endpoint, because it is
             * important that the loop break target matches
             * `successor'. So we have to move that interval's begin
             * point to the begin point of the candidate interval,
             * i.e. `begin'. But what if the interval we should extend
             * backward is not synthetic? This cannot happen,
             * fortunately, because it would mean that there is a jump
             * entering a loop via a block which is not the loop
             * header, so the CFG would not be reducible. */
            for (k = 0; k < cfg->loop_interval_count; ++k)
            {
                struct cfg_loop_interval *interval = &cfg->loop_intervals[k];

                if (interval->begin < successor->order_pos && successor->order_pos < interval->end)
                {
                    if (interval->synthetic)
                        interval->begin = min(begin, interval->begin);
                    VKD3D_ASSERT(begin >= interval->begin);
                }
            }

            if (action == ACTION_EXTEND)
                extend->begin = begin;
            else if ((ret = vsir_cfg_add_loop_interval(cfg, begin, successor->order_pos, true)) < 0)
                return ret;
        }
    }

    if (cfg->loop_intervals)
        qsort(cfg->loop_intervals, cfg->loop_interval_count, sizeof(*cfg->loop_intervals), compare_loop_intervals);

    if (TRACE_ON())
        for (i = 0; i < cfg->loop_interval_count; ++i)
            TRACE("%s loop interval %u - %u\n", cfg->loop_intervals[i].synthetic ? "Synthetic" : "Natural",
                    cfg->loop_intervals[i].begin, cfg->loop_intervals[i].end);

    return VKD3D_OK;
}

struct vsir_cfg_edge_action
{
    enum vsir_cfg_jump_type jump_type;
    unsigned int target;
    struct vsir_block *successor;
};

static void vsir_cfg_compute_edge_action(struct vsir_cfg *cfg, struct vsir_block *block,
        struct vsir_block *successor, struct vsir_cfg_edge_action *action)
{
    unsigned int i;

    action->target = UINT_MAX;
    action->successor = successor;

    if (successor->order_pos <= block->order_pos)
    {
        /* The successor is before the current block, so we have to
         * use `continue'. The target loop is the innermost that
         * contains the current block and has the successor as
         * `continue' target. */
        for (i = 0; i < cfg->loop_interval_count; ++i)
        {
            struct cfg_loop_interval *interval = &cfg->loop_intervals[i];

            if (interval->begin == successor->order_pos && block->order_pos < interval->end)
                action->target = i;

            if (interval->begin > successor->order_pos)
                break;
        }

        VKD3D_ASSERT(action->target != UINT_MAX);
        action->jump_type = JUMP_CONTINUE;
    }
    else
    {
        /* The successor is after the current block, so we have to use
         * `break', or possibly just jump to the following block. The
         * target loop is the outermost that contains the current
         * block and has the successor as `break' target. */
        for (i = 0; i < cfg->loop_interval_count; ++i)
        {
            struct cfg_loop_interval *interval = &cfg->loop_intervals[i];

            if (interval->begin <= block->order_pos && interval->end == successor->order_pos)
            {
                action->target = i;
                break;
            }
        }

        if (action->target == UINT_MAX)
        {
            VKD3D_ASSERT(successor->order_pos == block->order_pos + 1);
            action->jump_type = JUMP_NONE;
        }
        else
        {
            action->jump_type = JUMP_BREAK;
        }
    }
}

static enum vkd3d_result vsir_cfg_build_structured_program(struct vsir_cfg *cfg)
{
    unsigned int i, stack_depth = 1, open_interval_idx = 0;
    struct vsir_cfg_structure_list **stack = NULL;

    /* It's enough to allocate up to the maximum interval stacking
     * depth (plus one for the full program), but this is simpler. */
    if (!(stack = vkd3d_calloc(cfg->loop_interval_count + 1, sizeof(*stack))))
        goto fail;
    cfg->structured_program.end = cfg->order.count;
    stack[0] = &cfg->structured_program;

    for (i = 0; i < cfg->order.count; ++i)
    {
        struct vsir_block *block = cfg->order.blocks[i];
        struct vsir_cfg_structure *structure;
        struct vkd3d_shader_instruction *end;

        VKD3D_ASSERT(stack_depth > 0);

        /* Open loop intervals. */
        while (open_interval_idx < cfg->loop_interval_count)
        {
            struct cfg_loop_interval *interval = &cfg->loop_intervals[open_interval_idx];

            if (interval->begin != i)
                break;

            if (!(structure = vsir_cfg_structure_list_append(stack[stack_depth - 1], STRUCTURE_TYPE_LOOP)))
                goto fail;
            structure->u.loop.idx = open_interval_idx++;

            structure->u.loop.body.end = interval->end;
            stack[stack_depth++] = &structure->u.loop.body;
        }

        /* Execute the block. */
        if (!(structure = vsir_cfg_structure_list_append(stack[stack_depth - 1], STRUCTURE_TYPE_BLOCK)))
            goto fail;
        structure->u.block = block;

        /* Generate between zero and two jump instructions. */
        end = vsir_program_iterator_current(&block->end);
        switch (end->opcode)
        {
            case VSIR_OP_BRANCH:
            {
                struct vsir_cfg_edge_action action_true, action_false;
                bool invert_condition = false;

                if (vsir_operand_is_label(&end->src[0].reg))
                {
                    unsigned int target = label_from_src_operand(&end->src[0]);
                    struct vsir_block *successor = &cfg->blocks[target - 1];

                    vsir_cfg_compute_edge_action(cfg, block, successor, &action_true);
                    action_false = action_true;
                }
                else
                {
                    unsigned int target = label_from_src_operand(&end->src[1]);
                    struct vsir_block *successor = &cfg->blocks[target - 1];

                    vsir_cfg_compute_edge_action(cfg, block, successor, &action_true);

                    target = label_from_src_operand(&end->src[2]);
                    successor = &cfg->blocks[target - 1];

                    vsir_cfg_compute_edge_action(cfg, block, successor, &action_false);
                }

                /* This will happen if the branch is unconditional,
                 * but also if it's conditional with the same target
                 * in both branches, which can happen in some corner
                 * cases, e.g. when converting switch instructions to
                 * selection ladders. */
                if (action_true.successor == action_false.successor)
                {
                    VKD3D_ASSERT(action_true.jump_type == action_false.jump_type);
                }
                else
                {
                    /* At most one branch can just fall through to the
                     * next block, in which case we make sure it's the
                     * false branch. */
                    if (action_true.jump_type == JUMP_NONE)
                    {
                        invert_condition = true;
                    }
                    else if (stack_depth >= 2)
                    {
                        struct vsir_cfg_structure_list *inner_loop_frame = stack[stack_depth - 2];
                        struct vsir_cfg_structure *inner_loop = &inner_loop_frame->structures[inner_loop_frame->count - 1];

                        VKD3D_ASSERT(inner_loop->type == STRUCTURE_TYPE_LOOP);

                        /* Otherwise, if one of the branches is
                         * continue-ing the inner loop we're inside,
                         * make sure it's the false branch (because it
                         * will be optimized out later). */
                        if (action_true.jump_type == JUMP_CONTINUE && action_true.target == inner_loop->u.loop.idx)
                            invert_condition = true;
                    }

                    if (invert_condition)
                    {
                        struct vsir_cfg_edge_action tmp = action_true;
                        action_true = action_false;
                        action_false = tmp;
                    }

                    VKD3D_ASSERT(action_true.jump_type != JUMP_NONE);

                    if (!(structure = vsir_cfg_structure_list_append(stack[stack_depth - 1], STRUCTURE_TYPE_JUMP)))
                        goto fail;
                    structure->u.jump.type = action_true.jump_type;
                    structure->u.jump.target = action_true.target;
                    structure->u.jump.condition = &vsir_program_iterator_current(&block->end)->src[0];
                    structure->u.jump.invert_condition = invert_condition;
                }

                if (action_false.jump_type != JUMP_NONE)
                {
                    if (!(structure = vsir_cfg_structure_list_append(stack[stack_depth - 1], STRUCTURE_TYPE_JUMP)))
                        goto fail;
                    structure->u.jump.type = action_false.jump_type;
                    structure->u.jump.target = action_false.target;
                }
                break;
            }

            case VSIR_OP_RET:
                if (!(structure = vsir_cfg_structure_list_append(stack[stack_depth - 1], STRUCTURE_TYPE_JUMP)))
                    goto fail;
                structure->u.jump.type = JUMP_RET;
                break;

            default:
                vkd3d_unreachable();
        }

        /* Close loop intervals. */
        while (stack_depth > 0)
        {
            if (stack[stack_depth - 1]->end != i + 1)
                break;

            --stack_depth;
        }
    }

    VKD3D_ASSERT(stack_depth == 0);
    VKD3D_ASSERT(open_interval_idx == cfg->loop_interval_count);

    if (TRACE_ON())
        vsir_cfg_dump_structured_program(cfg);

    vkd3d_free(stack);

    return VKD3D_OK;

fail:
    vkd3d_free(stack);

    return VKD3D_ERROR_OUT_OF_MEMORY;
}

static void vsir_cfg_remove_trailing_continue(struct vsir_cfg *cfg,
        struct vsir_cfg_structure_list *list, unsigned int target)
{
    struct vsir_cfg_structure *last = &list->structures[list->count - 1];

    if (last->type == STRUCTURE_TYPE_JUMP && last->u.jump.type == JUMP_CONTINUE
            && !last->u.jump.condition && last->u.jump.target == target)
    {
        --list->count;
        VKD3D_ASSERT(cfg->loop_intervals[target].target_count > 0);
        --cfg->loop_intervals[target].target_count;
    }
}

static struct vsir_cfg_structure *vsir_cfg_get_trailing_break(struct vsir_cfg_structure_list *list)
{
    struct vsir_cfg_structure *structure;
    size_t count = list->count;

    if (count == 0)
        return NULL;

    structure = &list->structures[count - 1];

    if (structure->type != STRUCTURE_TYPE_JUMP || structure->u.jump.type != JUMP_BREAK
            || structure->u.jump.condition)
        return NULL;

    return structure;
}

/* When the last instruction in both branches of a selection construct
 * is an unconditional break, any of them can be moved after the
 * selection construct. If they break the same loop both of them can
 * be moved out, otherwise we can choose which one: we choose the one
 * that breaks the innermost loop, because we hope to eventually
 * remove the loop itself.
 *
 * In principle a similar movement could be done when the last
 * instructions are continue and continue, or continue and break. But
 * in practice I don't think those situations can happen given the
 * previous passes we do on the program, so we don't care. */
static enum vkd3d_result vsir_cfg_move_breaks_out_of_selections(struct vsir_cfg *cfg,
        struct vsir_cfg_structure_list *list)
{
    struct vsir_cfg_structure *selection, *if_break, *else_break, *new_break;
    unsigned int if_target, else_target, max_target;
    size_t pos = list->count - 1;

    selection = &list->structures[pos];
    VKD3D_ASSERT(selection->type == STRUCTURE_TYPE_SELECTION);

    if_break = vsir_cfg_get_trailing_break(&selection->u.selection.if_body);
    else_break = vsir_cfg_get_trailing_break(&selection->u.selection.else_body);

    if (!if_break || !else_break)
        return VKD3D_OK;

    if_target = if_break->u.jump.target;
    else_target = else_break->u.jump.target;
    max_target = max(if_target, else_target);

    if (!(new_break = vsir_cfg_structure_list_append(list, STRUCTURE_TYPE_JUMP)))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    new_break->u.jump.type = JUMP_BREAK;
    new_break->u.jump.target = max_target;
    ++cfg->loop_intervals[max_target].target_count;

    /* Pointer `selection' could have been invalidated by the append
     * operation. */
    selection = &list->structures[pos];
    VKD3D_ASSERT(selection->type == STRUCTURE_TYPE_SELECTION);

    if (if_target == max_target)
    {
        --selection->u.selection.if_body.count;
        VKD3D_ASSERT(cfg->loop_intervals[if_target].target_count > 0);
        --cfg->loop_intervals[if_target].target_count;
    }

    if (else_target == max_target)
    {
        --selection->u.selection.else_body.count;
        VKD3D_ASSERT(cfg->loop_intervals[else_target].target_count > 0);
        --cfg->loop_intervals[else_target].target_count;
    }

    /* If a branch becomes empty, make it the else branch, so we save a block. */
    if (selection->u.selection.if_body.count == 0)
    {
        struct vsir_cfg_structure_list tmp;

        selection->u.selection.invert_condition = !selection->u.selection.invert_condition;
        tmp = selection->u.selection.if_body;
        selection->u.selection.if_body = selection->u.selection.else_body;
        selection->u.selection.else_body = tmp;
    }

    return VKD3D_OK;
}

static enum vkd3d_result vsir_cfg_move_breaks_out_of_selections_recursively(struct vsir_cfg *cfg,
        struct vsir_cfg_structure_list *list)
{
    struct vsir_cfg_structure *trailing;

    if (list->count == 0)
        return VKD3D_OK;

    trailing = &list->structures[list->count - 1];

    if (trailing->type != STRUCTURE_TYPE_SELECTION)
        return VKD3D_OK;

    vsir_cfg_move_breaks_out_of_selections_recursively(cfg, &trailing->u.selection.if_body);
    vsir_cfg_move_breaks_out_of_selections_recursively(cfg, &trailing->u.selection.else_body);

    return vsir_cfg_move_breaks_out_of_selections(cfg, list);
}

static enum vkd3d_result vsir_cfg_synthesize_selections(struct vsir_cfg *cfg,
        struct vsir_cfg_structure_list *list)
{
    enum vkd3d_result ret;
    size_t i;

    for (i = 0; i < list->count; ++i)
    {
        struct vsir_cfg_structure *structure = &list->structures[i], new_selection, *new_jump;

        if (structure->type != STRUCTURE_TYPE_JUMP || !structure->u.jump.condition)
            continue;

        vsir_cfg_structure_init(&new_selection, STRUCTURE_TYPE_SELECTION);
        new_selection.u.selection.condition = structure->u.jump.condition;
        new_selection.u.selection.invert_condition = structure->u.jump.invert_condition;

        if (!(new_jump = vsir_cfg_structure_list_append(&new_selection.u.selection.if_body,
                STRUCTURE_TYPE_JUMP)))
            return VKD3D_ERROR_OUT_OF_MEMORY;
        new_jump->u.jump.type = structure->u.jump.type;
        new_jump->u.jump.target = structure->u.jump.target;

        /* Move the rest of the structure list in the else branch
         * rather than leaving it after the selection construct. The
         * reason is that this is more conducive to further
         * optimization, because all the conditional `break's appear
         * as the last instruction of a branch of a cascade of
         * selection constructs at the end of the structure list we're
         * processing, instead of being buried in the middle of the
         * structure list itself. */
        if ((ret = vsir_cfg_structure_list_append_from_region(&new_selection.u.selection.else_body,
                &list->structures[i + 1], list->count - i - 1)) < 0)
            return ret;

        *structure = new_selection;
        list->count = i + 1;

        if ((ret = vsir_cfg_synthesize_selections(cfg, &structure->u.selection.else_body)) < 0)
            return ret;

        if ((ret = vsir_cfg_move_breaks_out_of_selections(cfg, list)) < 0)
            return ret;

        break;
    }

    return VKD3D_OK;
}

static enum vkd3d_result vsir_cfg_append_loop(struct vsir_cfg *cfg,
        struct vsir_cfg_structure_list *new_list, struct vsir_cfg_structure *loop)
{
    struct vsir_cfg_structure_list *loop_body = &loop->u.loop.body;
    unsigned int target, loop_idx = loop->u.loop.idx;
    struct vsir_cfg_structure *trailing_break;
    enum vkd3d_result ret;

    trailing_break = vsir_cfg_get_trailing_break(loop_body);

    /* If the loop's last instruction is not a break, we cannot remove
     * the loop itself. */
    if (!trailing_break)
    {
        if ((ret = vsir_cfg_structure_list_append_from_region(new_list, loop, 1)) < 0)
            return ret;
        memset(loop, 0, sizeof(*loop));
        return VKD3D_OK;
    }

    target = trailing_break->u.jump.target;
    VKD3D_ASSERT(cfg->loop_intervals[target].target_count > 0);

    /* If the loop is not targeted by any jump, we can remove it. The
     * trailing `break' then targets another loop, so we have to keep
     * it. */
    if (cfg->loop_intervals[loop_idx].target_count == 0)
    {
        if ((ret = vsir_cfg_structure_list_append_from_region(new_list,
                &loop_body->structures[0], loop_body->count)) < 0)
            return ret;
        loop_body->count = 0;
        return VKD3D_OK;
    }

    /* If the loop is targeted only by its own trailing `break'
     * instruction, then we can remove it together with the `break'
     * itself. */
    if (target == loop_idx && cfg->loop_intervals[loop_idx].target_count == 1)
    {
        --cfg->loop_intervals[loop_idx].target_count;
        if ((ret = vsir_cfg_structure_list_append_from_region(new_list,
                &loop_body->structures[0], loop_body->count - 1)) < 0)
            return ret;
        loop_body->count = 0;
        return VKD3D_OK;
    }

    if ((ret = vsir_cfg_structure_list_append_from_region(new_list, loop, 1)) < 0)
        return ret;
    memset(loop, 0, sizeof(*loop));

    return VKD3D_OK;
}

static enum vkd3d_result vsir_cfg_optimize_recurse(struct vsir_cfg *cfg, struct vsir_cfg_structure_list *list)
{
    struct vsir_cfg_structure_list old_list = *list, *new_list = list;
    enum vkd3d_result ret;
    size_t i;

    memset(new_list, 0, sizeof(*new_list));

    for (i = 0; i < old_list.count; ++i)
    {
        struct vsir_cfg_structure *loop = &old_list.structures[i], *selection;
        struct vsir_cfg_structure_list *loop_body;

        if (loop->type != STRUCTURE_TYPE_LOOP)
        {
            if ((ret = vsir_cfg_structure_list_append_from_region(new_list, loop, 1)) < 0)
                goto out;
            memset(loop, 0, sizeof(*loop));
            continue;
        }

        loop_body = &loop->u.loop.body;

        if (loop_body->count == 0)
        {
            if ((ret = vsir_cfg_structure_list_append_from_region(new_list, loop, 1)) < 0)
                goto out;
            memset(loop, 0, sizeof(*loop));
            continue;
        }

        vsir_cfg_remove_trailing_continue(cfg, loop_body, loop->u.loop.idx);

        if ((ret = vsir_cfg_optimize_recurse(cfg, loop_body)) < 0)
            goto out;

        if ((ret = vsir_cfg_synthesize_selections(cfg, loop_body)) < 0)
            goto out;

        if ((ret = vsir_cfg_append_loop(cfg, new_list, loop)) < 0)
            goto out;

        /* If the last pushed instruction is a selection and one of the branches terminates with a
         * `break', start pushing to the other branch, in the hope of eventually push a `break'
         * there too and be able to remove a loop. */
        if (new_list->count == 0)
            continue;

        selection = &new_list->structures[new_list->count - 1];

        if (selection->type == STRUCTURE_TYPE_SELECTION)
        {
            if (vsir_cfg_get_trailing_break(&selection->u.selection.if_body))
                new_list = &selection->u.selection.else_body;
            else if (vsir_cfg_get_trailing_break(&selection->u.selection.else_body))
                new_list = &selection->u.selection.if_body;
        }
    }

    ret = vsir_cfg_move_breaks_out_of_selections_recursively(cfg, list);

out:
    vsir_cfg_structure_list_cleanup(&old_list);

    return ret;
}

static void vsir_cfg_count_targets(struct vsir_cfg *cfg, struct vsir_cfg_structure_list *list)
{
    size_t i;

    for (i = 0; i < list->count; ++i)
    {
        struct vsir_cfg_structure *structure = &list->structures[i];

        switch (structure->type)
        {
            case STRUCTURE_TYPE_BLOCK:
                break;

            case STRUCTURE_TYPE_LOOP:
                vsir_cfg_count_targets(cfg, &structure->u.loop.body);
                break;

            case STRUCTURE_TYPE_SELECTION:
                vsir_cfg_count_targets(cfg, &structure->u.selection.if_body);
                vsir_cfg_count_targets(cfg, &structure->u.selection.else_body);
                break;

            case STRUCTURE_TYPE_JUMP:
                if (structure->u.jump.type == JUMP_BREAK || structure->u.jump.type == JUMP_CONTINUE)
                    ++cfg->loop_intervals[structure->u.jump.target].target_count;
                break;
        }
    }
}

/* Trampolines are code gadgets used to emulate multilevel jumps (which are not natively supported
 * by SPIR-V). A trampoline is inserted just after a loop and checks whether control has reached the
 * intended site (i.e., we just jumped out of the target block) or if other levels of jumping are
 * needed. For each jump a trampoline is required for all the loops between the jump itself and the
 * target loop, excluding the target loop itself. */
static void vsir_cfg_mark_trampolines(struct vsir_cfg *cfg, struct vsir_cfg_structure_list *list,
        struct vsir_cfg_structure *loop)
{
    size_t i;

    for (i = 0; i < list->count; ++i)
    {
        struct vsir_cfg_structure *structure = &list->structures[i];

        switch (structure->type)
        {
            case STRUCTURE_TYPE_BLOCK:
                break;

            case STRUCTURE_TYPE_LOOP:
                structure->u.loop.outer_loop = loop;
                vsir_cfg_mark_trampolines(cfg, &structure->u.loop.body, structure);
                break;

            case STRUCTURE_TYPE_SELECTION:
                vsir_cfg_mark_trampolines(cfg, &structure->u.selection.if_body, loop);
                vsir_cfg_mark_trampolines(cfg, &structure->u.selection.else_body, loop);
                break;

            case STRUCTURE_TYPE_JUMP:
            {
                struct vsir_cfg_structure *l;
                if (structure->u.jump.type != JUMP_BREAK && structure->u.jump.type != JUMP_CONTINUE)
                    break;
                for (l = loop; l && l->u.loop.idx != structure->u.jump.target; l = l->u.loop.outer_loop)
                {
                    VKD3D_ASSERT(l->type == STRUCTURE_TYPE_LOOP);
                    l->u.loop.needs_trampoline = true;
                }
                break;
            }
        }
    }
}

/* Launchers are the counterpart of trampolines. A launcher is inserted just before a jump, and
 * writes in a well-known variable what is the target of the jump. Trampolines will then read that
 * variable to decide how to redirect the jump to its intended target. A launcher is needed each
 * time the innermost loop containing the jump itself has a trampoline (independently of whether the
 * jump is targeting that loop or not). */
static void vsir_cfg_mark_launchers(struct vsir_cfg *cfg, struct vsir_cfg_structure_list *list,
        struct vsir_cfg_structure *loop)
{
    size_t i;

    for (i = 0; i < list->count; ++i)
    {
        struct vsir_cfg_structure *structure = &list->structures[i];

        switch (structure->type)
        {
            case STRUCTURE_TYPE_BLOCK:
                break;

            case STRUCTURE_TYPE_LOOP:
                vsir_cfg_mark_launchers(cfg, &structure->u.loop.body, structure);
                break;

            case STRUCTURE_TYPE_SELECTION:
                vsir_cfg_mark_launchers(cfg, &structure->u.selection.if_body, loop);
                vsir_cfg_mark_launchers(cfg, &structure->u.selection.else_body, loop);
                break;

            case STRUCTURE_TYPE_JUMP:
                if (structure->u.jump.type != JUMP_BREAK && structure->u.jump.type != JUMP_CONTINUE)
                    break;
                VKD3D_ASSERT(loop && loop->type == STRUCTURE_TYPE_LOOP);
                if (loop->u.loop.needs_trampoline)
                    structure->u.jump.needs_launcher = true;
                break;
        }
    }
}

static enum vkd3d_result vsir_cfg_optimize(struct vsir_cfg *cfg)
{
    enum vkd3d_result ret;

    vsir_cfg_count_targets(cfg, &cfg->structured_program);

    ret = vsir_cfg_optimize_recurse(cfg, &cfg->structured_program);

    /* Trampolines and launchers cannot be marked with the same pass,
     * because a jump might have to be marked as launcher even when it
     * targets its innermost loop, if other jumps in the same loop
     * need a trampoline anyway. So launchers can be discovered only
     * once all the trampolines are known. */
    vsir_cfg_mark_trampolines(cfg, &cfg->structured_program, NULL);
    vsir_cfg_mark_launchers(cfg, &cfg->structured_program, NULL);

    if (TRACE_ON())
        vsir_cfg_dump_structured_program(cfg);

    return ret;
}

static enum vkd3d_result vsir_cfg_structure_list_emit(struct vsir_cfg *cfg,
        struct vsir_cfg_structure_list *list, unsigned int loop_idx);

static enum vkd3d_result vsir_cfg_structure_list_emit_block(struct vsir_cfg *cfg,
        struct vsir_block *block)
{
    struct vsir_cfg_emit_target *target = cfg->target;
    struct vkd3d_shader_instruction *ins, *end, *dst;
    struct vsir_program_iterator it;

    it = block->begin;
    end = vsir_program_iterator_current(&block->end);

    for (ins = vsir_program_iterator_current(&it); ins != end; ins = vsir_program_iterator_next(&it))
    {
        if (!(dst = shader_instruction_array_append(&target->instructions)))
            return VKD3D_ERROR_OUT_OF_MEMORY;
        VKD3D_ASSERT(dst);
        *dst = *ins;
    }

    return VKD3D_OK;
}

static enum vkd3d_result vsir_cfg_structure_list_emit_loop(struct vsir_cfg *cfg,
        struct vsir_cfg_structure_loop *loop, unsigned int loop_idx)
{
    struct vsir_cfg_emit_target *target = cfg->target;
    const struct vkd3d_shader_location no_loc = {0};
    struct vkd3d_shader_instruction *ins;
    enum vkd3d_result ret;

    if (!(ins = shader_instruction_array_append(&target->instructions)))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    vsir_instruction_init(ins, &no_loc, VSIR_OP_LOOP);

    if ((ret = vsir_cfg_structure_list_emit(cfg, &loop->body, loop->idx)) < 0)
        return ret;

    if (!(ins = shader_instruction_array_append(&target->instructions)))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    vsir_instruction_init(ins, &no_loc, VSIR_OP_ENDLOOP);

    /* Add a trampoline to implement multilevel jumping depending on the stored
     * jump_target value. */
    if (loop->needs_trampoline)
    {
        /* If the multilevel jump is a `continue' and the target is the loop we're inside
         * right now, then we can finally do the `continue'. */
        const unsigned int outer_continue_target = loop_idx << 1 | 1;
        /* If the multilevel jump is a `continue' to any other target, or if it is a `break'
         * and the target is not the loop we just finished emitting, then it means that
         * we have to reach an outer loop, so we keep breaking. */
        const unsigned int inner_break_target = loop->idx << 1;

        if (!(ins = shader_instruction_array_append(&target->instructions)))
            return VKD3D_ERROR_OUT_OF_MEMORY;
        if (!vsir_instruction_init_with_params(cfg->program, ins, &no_loc, VSIR_OP_IEQ, 1, 2))
        {
            vkd3d_shader_instruction_make_nop(ins);
            return VKD3D_ERROR_OUT_OF_MEMORY;
        }

        ++target->temp_count;

        vsir_dst_operand_init_temp_bool(&ins->dst[0], target->temp_count - 1);
        vsir_src_operand_init_temp_u32(&ins->src[0], target->jump_target_temp_idx);
        vsir_src_operand_init_const_u32(&ins->src[1], outer_continue_target);

        if (!(ins = shader_instruction_array_append(&target->instructions)))
            return VKD3D_ERROR_OUT_OF_MEMORY;
        if (!vsir_instruction_init_with_params(cfg->program, ins, &no_loc, VSIR_OP_CONTINUEP, 0, 1))
        {
            vkd3d_shader_instruction_make_nop(ins);
            return VKD3D_ERROR_OUT_OF_MEMORY;
        }

        vsir_src_operand_init_temp_bool(&ins->src[0], target->temp_count - 1);

        ins = shader_instruction_array_append(&target->instructions);
        if (!vsir_instruction_init_with_params(cfg->program, ins, &no_loc, VSIR_OP_IEQ, 1, 2))
        {
            vkd3d_shader_instruction_make_nop(ins);
            return VKD3D_ERROR_OUT_OF_MEMORY;
        }

        ++target->temp_count;

        vsir_dst_operand_init_temp_bool(&ins->dst[0], target->temp_count - 1);
        vsir_src_operand_init_temp_u32(&ins->src[0], target->jump_target_temp_idx);
        vsir_src_operand_init_const_u32(&ins->src[1], inner_break_target);

        if (!(ins = shader_instruction_array_append(&target->instructions)))
            return VKD3D_ERROR_OUT_OF_MEMORY;
        if (!vsir_instruction_init_with_params(cfg->program, ins, &no_loc, VSIR_OP_BREAKP, 0, 1))
        {
            vkd3d_shader_instruction_make_nop(ins);
            return VKD3D_ERROR_OUT_OF_MEMORY;
        }
        ins->flags |= VKD3D_SHADER_CONDITIONAL_OP_Z;

        vsir_src_operand_init_temp_bool(&ins->src[0], target->temp_count - 1);
    }

    return VKD3D_OK;
}

static enum vkd3d_result vsir_cfg_structure_list_emit_selection(struct vsir_cfg *cfg,
        struct vsir_cfg_structure_selection *selection, unsigned int loop_idx)
{
    struct vsir_cfg_emit_target *target = cfg->target;
    const struct vkd3d_shader_location no_loc = {0};
    struct vkd3d_shader_instruction *ins;
    enum vkd3d_result ret;

    if (!(ins = shader_instruction_array_append(&target->instructions)))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    if (!vsir_instruction_init_with_params(cfg->program, ins, &no_loc, VSIR_OP_IF, 0, 1))
    {
        vkd3d_shader_instruction_make_nop(ins);
        return VKD3D_ERROR_OUT_OF_MEMORY;
    }

    ins->src[0] = *selection->condition;

    if (selection->invert_condition)
        ins->flags |= VKD3D_SHADER_CONDITIONAL_OP_Z;

    if ((ret = vsir_cfg_structure_list_emit(cfg, &selection->if_body, loop_idx)) < 0)
        return ret;

    if (selection->else_body.count != 0)
    {
        if (!(ins = shader_instruction_array_append(&target->instructions)))
            return VKD3D_ERROR_OUT_OF_MEMORY;

        vsir_instruction_init(ins, &no_loc, VSIR_OP_ELSE);

        if ((ret = vsir_cfg_structure_list_emit(cfg, &selection->else_body, loop_idx)) < 0)
            return ret;
    }

    if (!(ins = shader_instruction_array_append(&target->instructions)))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    vsir_instruction_init(ins, &no_loc, VSIR_OP_ENDIF);

    return VKD3D_OK;
}

static enum vkd3d_result vsir_cfg_structure_list_emit_jump(struct vsir_cfg *cfg,
        struct vsir_cfg_structure_jump *jump, unsigned int loop_idx)
{
    struct vsir_cfg_emit_target *target = cfg->target;
    const struct vkd3d_shader_location no_loc = {0};
    /* Encode the jump target as the loop index plus a bit to remember whether
     * we're breaking or continue-ing. */
    unsigned int jump_target = jump->target << 1;
    struct vkd3d_shader_instruction *ins;
    enum vkd3d_shader_opcode opcode;

    switch (jump->type)
    {
        case JUMP_CONTINUE:
            /* If we're continue-ing the loop we're directly inside, then we can emit a
             * `continue'. Otherwise we first have to break all the loops between here
             * and the loop to continue, recording our intention to continue
             * in the lowest bit of jump_target. */
            if (jump->target == loop_idx)
            {
                opcode = jump->condition ? VSIR_OP_CONTINUEP : VSIR_OP_CONTINUE;
                break;
            }
            jump_target |= 1;
            /* fall through */

        case JUMP_BREAK:
            opcode = jump->condition ? VSIR_OP_BREAKP : VSIR_OP_BREAK;
            break;

        case JUMP_RET:
            VKD3D_ASSERT(!jump->condition);
            opcode = VSIR_OP_RET;
            break;

        default:
            vkd3d_unreachable();
    }

    if (jump->needs_launcher)
    {
        if (!(ins = shader_instruction_array_append(&target->instructions)))
            return VKD3D_ERROR_OUT_OF_MEMORY;
        if (!vsir_instruction_init_with_params(cfg->program, ins, &no_loc, VSIR_OP_MOV, 1, 1))
        {
            vkd3d_shader_instruction_make_nop(ins);
            return VKD3D_ERROR_OUT_OF_MEMORY;
        }

        vsir_dst_operand_init_temp_u32(&ins->dst[0], target->jump_target_temp_idx);
        vsir_src_operand_init_const_u32(&ins->src[0], jump_target);
    }

    if (!(ins = shader_instruction_array_append(&target->instructions)))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    if (!vsir_instruction_init_with_params(cfg->program, ins, &no_loc, opcode, 0, !!jump->condition))
    {
        vkd3d_shader_instruction_make_nop(ins);
        return VKD3D_ERROR_OUT_OF_MEMORY;
    }

    if (jump->invert_condition)
        ins->flags |= VKD3D_SHADER_CONDITIONAL_OP_Z;

    if (jump->condition)
        ins->src[0] = *jump->condition;

    return VKD3D_OK;
}

static enum vkd3d_result vsir_cfg_structure_list_emit(struct vsir_cfg *cfg,
        struct vsir_cfg_structure_list *list, unsigned int loop_idx)
{
    enum vkd3d_result ret;
    size_t i;

    for (i = 0; i < list->count; ++i)
    {
        struct vsir_cfg_structure *structure = &list->structures[i];

        switch (structure->type)
        {
            case STRUCTURE_TYPE_BLOCK:
                if ((ret = vsir_cfg_structure_list_emit_block(cfg, structure->u.block)) < 0)
                    return ret;
                break;

            case STRUCTURE_TYPE_LOOP:
                if ((ret = vsir_cfg_structure_list_emit_loop(cfg, &structure->u.loop, loop_idx)) < 0)
                    return ret;
                break;

            case STRUCTURE_TYPE_SELECTION:
                if ((ret = vsir_cfg_structure_list_emit_selection(cfg, &structure->u.selection,
                        loop_idx)) < 0)
                    return ret;
                break;

            case STRUCTURE_TYPE_JUMP:
                if ((ret = vsir_cfg_structure_list_emit_jump(cfg, &structure->u.jump,
                        loop_idx)) < 0)
                    return ret;
                break;

            default:
                vkd3d_unreachable();
        }
    }

    return VKD3D_OK;
}

static enum vkd3d_result vsir_cfg_emit_structured_program(struct vsir_cfg *cfg)
{
    return vsir_cfg_structure_list_emit(cfg, &cfg->structured_program, UINT_MAX);
}

static enum vkd3d_result vsir_program_structurize_function(struct vsir_program *program,
        struct vkd3d_shader_message_context *message_context,
        struct vsir_cfg_emit_target *target, struct vsir_program_iterator *it)
{
    enum vkd3d_result ret;
    struct vsir_cfg cfg;

    if ((ret = vsir_cfg_init(&cfg, program, message_context, target, it)) < 0)
        return ret;

    vsir_cfg_compute_dominators(&cfg);

    if ((ret = vsir_cfg_compute_loops(&cfg)) < 0)
        goto out;

    if ((ret = vsir_cfg_sort_nodes(&cfg)) < 0)
        goto out;

    if ((ret = vsir_cfg_generate_synthetic_loop_intervals(&cfg)) < 0)
        goto out;

    if ((ret = vsir_cfg_build_structured_program(&cfg)) < 0)
        goto out;

    if ((ret = vsir_cfg_optimize(&cfg)) < 0)
        goto out;

    ret = vsir_cfg_emit_structured_program(&cfg);

out:
    vsir_cfg_cleanup(&cfg);

    return ret;
}

static enum vkd3d_result vsir_program_structurize(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct vkd3d_shader_message_context *message_context = ctx->message_context;
    struct vkd3d_shader_instruction *ins, *dst;
    struct vsir_cfg_emit_target target = {0};
    enum vkd3d_result ret;

    VKD3D_ASSERT(program->cf_type == VSIR_CF_BLOCKS);

    target.jump_target_temp_idx = program->temp_count;
    target.temp_count = program->temp_count + 1;

    if (!shader_instruction_array_init(&target.instructions, 0))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    for (ins = vsir_program_iterator_head(&it); ins;)
    {
        switch (ins->opcode)
        {
            case VSIR_OP_LABEL:
                VKD3D_ASSERT(program->shader_version.type != VKD3D_SHADER_TYPE_HULL);
                TRACE("Structurizing a non-hull shader.\n");
                if ((ret = vsir_program_structurize_function(program, message_context, &target, &it)) < 0)
                    goto fail;
                ins = vsir_program_iterator_current(&it);
                VKD3D_ASSERT(!ins);
                break;

            case VSIR_OP_HS_CONTROL_POINT_PHASE:
            case VSIR_OP_HS_FORK_PHASE:
            case VSIR_OP_HS_JOIN_PHASE:
                VKD3D_ASSERT(program->shader_version.type == VKD3D_SHADER_TYPE_HULL);
                TRACE("Structurizing phase %u of a hull shader.\n", ins->opcode);

                dst = shader_instruction_array_append(&target.instructions);
                *dst = *ins;

                vsir_program_iterator_next(&it);
                if ((ret = vsir_program_structurize_function(program, message_context, &target, &it)) < 0)
                    goto fail;
                ins = vsir_program_iterator_current(&it);
                break;

            default:
                if (!(dst = shader_instruction_array_append(&target.instructions)))
                    return VKD3D_ERROR_OUT_OF_MEMORY;
                *dst = *ins;
                ins = vsir_program_iterator_next(&it);
                break;
        }
    }

    vsir_program_replace_instructions(program, &target.instructions);
    program->temp_count = target.temp_count;
    program->cf_type = VSIR_CF_STRUCTURED;

    return VKD3D_OK;

fail:
    shader_instruction_array_cleanup(&target.instructions);

    return ret;
}

static void register_map_undominated_use(struct vsir_operand *reg, struct ssas_to_temps_alloc *alloc,
        struct vsir_block *block, struct vsir_block **origin_blocks)
{
    unsigned int i;

    if (vsir_operand_is_ssa(reg))
    {
        i = reg->idx[0].offset;
        if (alloc->table[i] == UINT_MAX && !vsir_block_dominates(origin_blocks[i], block))
            alloc->table[i] = alloc->next_temp_idx++;
    }

    for (i = 0; i < reg->idx_count; ++i)
        if (reg->idx[i].rel_addr)
            register_map_undominated_use(&reg->idx[i].rel_addr->reg, alloc, block, origin_blocks);
}

/* Drivers are not necessarily optimised to handle very large numbers of temps. For example,
 * using them only where necessary fixes stuttering issues in Horizon Zero Dawn on RADV.
 * This can also result in the backend emitting less code because temps typically need an
 * access chain and a load/store. Conversion of phi SSA values to temps should eliminate all
 * undominated SSA use, but structurisation may create new occurrences. */
static enum vkd3d_result vsir_cfg_materialize_undominated_ssas_to_temps(struct vsir_cfg *cfg)
{
    struct vsir_program *program = cfg->program;
    struct vkd3d_shader_instruction *ins, *end;
    struct ssas_to_temps_alloc alloc = {0};
    struct vsir_block **origin_blocks;
    struct vsir_program_iterator it;
    unsigned int j;
    size_t i;

    if (!(origin_blocks = vkd3d_calloc(program->ssa_count, sizeof(*origin_blocks))))
    {
        ERR("Failed to allocate origin block array.\n");
        return VKD3D_ERROR_OUT_OF_MEMORY;
    }
    if (!ssas_to_temps_alloc_init(&alloc, program->ssa_count, program->temp_count))
    {
        vkd3d_free(origin_blocks);
        return VKD3D_ERROR_OUT_OF_MEMORY;
    }

    for (i = 0; i < cfg->block_count; ++i)
    {
        struct vsir_block *block = &cfg->blocks[i];

        if (block->label == 0)
            continue;

        it = block->begin;
        end = vsir_program_iterator_current(&block->end);
        for (ins = vsir_program_iterator_current(&it); ins != end; ins = vsir_program_iterator_next(&it))
        {
            for (j = 0; j < ins->dst_count; ++j)
            {
                if (vsir_operand_is_ssa(&ins->dst[j].reg))
                    origin_blocks[ins->dst[j].reg.idx[0].offset] = block;
            }
        }
    }

    for (i = 0; i < cfg->block_count; ++i)
    {
        struct vsir_block *block = &cfg->blocks[i];

        if (block->label == 0)
            continue;

        it = block->begin;
        end = vsir_program_iterator_current(&block->end);
        for (ins = vsir_program_iterator_current(&it); ins != end; ins = vsir_program_iterator_next(&it))
        {
            for (j = 0; j < ins->src_count; ++j)
                register_map_undominated_use(&ins->src[j].reg, &alloc, block, origin_blocks);
        }
    }

    if (alloc.next_temp_idx == program->temp_count)
        goto done;

    TRACE("Emitting temps for %u values with undominated usage.\n", alloc.next_temp_idx - program->temp_count);

    it = cfg->function_begin;
    end = vsir_program_iterator_current(&cfg->function_end);
    for (ins = vsir_program_iterator_current(&it); ins != end; ins = vsir_program_iterator_next(&it))
    {
        for (j = 0; j < ins->dst_count; ++j)
            materialize_ssas_to_temps_process_reg(program, &alloc, &ins->dst[j].reg);

        for (j = 0; j < ins->src_count; ++j)
            materialize_ssas_to_temps_process_reg(program, &alloc, &ins->src[j].reg);
    }

    program->temp_count = alloc.next_temp_idx;
done:
    vkd3d_free(origin_blocks);
    vkd3d_free(alloc.table);

    return VKD3D_OK;
}

static enum vkd3d_result vsir_program_materialize_undominated_ssas_to_temps_in_function(struct vsir_program *program,
        struct vkd3d_shader_message_context *message_context, struct vsir_program_iterator *it)
{
    enum vkd3d_result ret;
    struct vsir_cfg cfg;

    if ((ret = vsir_cfg_init(&cfg, program, message_context, NULL, it)) < 0)
        return ret;

    vsir_cfg_compute_dominators(&cfg);

    ret = vsir_cfg_materialize_undominated_ssas_to_temps(&cfg);

    vsir_cfg_cleanup(&cfg);

    return ret;
}

static enum vkd3d_result vsir_program_materialize_undominated_ssas_to_temps(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct vkd3d_shader_message_context *message_context = ctx->message_context;
    struct vkd3d_shader_instruction *ins;
    enum vkd3d_result ret;

    VKD3D_ASSERT(program->cf_type == VSIR_CF_BLOCKS);

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_current(&it))
    {
        switch (ins->opcode)
        {
            case VSIR_OP_LABEL:
                VKD3D_ASSERT(program->shader_version.type != VKD3D_SHADER_TYPE_HULL);
                TRACE("Materializing undominated SSAs in a non-hull shader.\n");
                if ((ret = vsir_program_materialize_undominated_ssas_to_temps_in_function(
                        program, message_context, &it)) < 0)
                    return ret;
                break;

            case VSIR_OP_HS_CONTROL_POINT_PHASE:
            case VSIR_OP_HS_FORK_PHASE:
            case VSIR_OP_HS_JOIN_PHASE:
                VKD3D_ASSERT(program->shader_version.type == VKD3D_SHADER_TYPE_HULL);
                TRACE("Materializing undominated SSAs in phase %u of a hull shader.\n", ins->opcode);
                vsir_program_iterator_next(&it);
                if ((ret = vsir_program_materialize_undominated_ssas_to_temps_in_function(
                        program, message_context, &it)) < 0)
                    return ret;
                break;

            default:
                vsir_program_iterator_next(&it);
                break;
        }
    }

    return VKD3D_OK;
}

static bool use_flat_interpolation(const struct vsir_program *program,
        struct vkd3d_shader_message_context *message_context, bool *flat)
{
    const struct vkd3d_shader_parameter1 *parameter;

    *flat = false;

    if (!(parameter = vsir_program_get_parameter(program, VKD3D_SHADER_PARAMETER_NAME_FLAT_INTERPOLATION)))
        return true;

    if (parameter->type != VKD3D_SHADER_PARAMETER_TYPE_IMMEDIATE_CONSTANT)
    {
        vkd3d_shader_error(message_context, NULL, VKD3D_SHADER_ERROR_VSIR_NOT_IMPLEMENTED,
                "Unsupported flat interpolation parameter type %#x.", parameter->type);
        return false;
    }
    if (parameter->data_type != VKD3D_SHADER_PARAMETER_DATA_TYPE_UINT32)
    {
        vkd3d_shader_error(message_context, NULL, VKD3D_SHADER_ERROR_VSIR_INVALID_DATA_TYPE,
                "Invalid flat interpolation parameter data type %#x.", parameter->data_type);
        return false;
    }

    *flat = parameter->u.immediate_constant.u.u32;
    return true;
}

static enum vkd3d_result vsir_program_apply_flat_interpolation(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    unsigned int i;
    bool flat;

    if (program->shader_version.type != VKD3D_SHADER_TYPE_PIXEL || program->shader_version.major >= 4)
        return VKD3D_OK;

    if (!use_flat_interpolation(program, ctx->message_context, &flat))
        return VKD3D_ERROR_INVALID_ARGUMENT;

    if (!flat)
        return VKD3D_OK;

    for (i = 0; i < program->input_signature.element_count; ++i)
    {
        struct vsir_signature_element *element = &program->input_signature.elements[i];

        if (!ascii_strcasecmp(element->semantic_name, "COLOR"))
            element->interpolation_mode = VKD3DSIM_CONSTANT;
    }

    return VKD3D_OK;
}

static enum vkd3d_result insert_alpha_test_before_ret(struct vsir_program *program,
        struct vsir_program_iterator *it, enum vkd3d_shader_comparison_func compare_func,
        const struct vkd3d_shader_parameter1 *ref, uint32_t colour_signature_idx,
        uint32_t colour_temp, struct vkd3d_shader_message_context *message_context)
{
    struct vkd3d_shader_location loc = vsir_program_iterator_current(it)->location;
    struct vkd3d_shader_instruction *ins;

    static const struct
    {
        enum vkd3d_shader_opcode float_opcode;
        enum vkd3d_shader_opcode uint_opcode;
        bool swap;
    }
    opcodes[] =
    {
        [VKD3D_SHADER_COMPARISON_FUNC_EQUAL]         = {VSIR_OP_EQO, VSIR_OP_IEQ},
        [VKD3D_SHADER_COMPARISON_FUNC_NOT_EQUAL]     = {VSIR_OP_NEO, VSIR_OP_INE},
        [VKD3D_SHADER_COMPARISON_FUNC_GREATER_EQUAL] = {VSIR_OP_GEO, VSIR_OP_UGE},
        [VKD3D_SHADER_COMPARISON_FUNC_LESS]          = {VSIR_OP_LTO, VSIR_OP_ULT},
        [VKD3D_SHADER_COMPARISON_FUNC_LESS_EQUAL]    = {VSIR_OP_GEO, VSIR_OP_UGE, true},
        [VKD3D_SHADER_COMPARISON_FUNC_GREATER]       = {VSIR_OP_LTO, VSIR_OP_ULT, true},
    };

    if (compare_func == VKD3D_SHADER_COMPARISON_FUNC_NEVER)
    {
        if (!(ins = vsir_program_iterator_insert_before_and_move(it, 1)))
            return VKD3D_ERROR_OUT_OF_MEMORY;

        vsir_instruction_init_with_params(program, ins, &loc, VSIR_OP_DISCARD, 0, 1);
        ins->flags = VKD3D_SHADER_CONDITIONAL_OP_Z;
        vsir_src_operand_init_const_u32(&ins->src[0], 0);
        vsir_program_iterator_next(it);

        return VKD3D_OK;
    }

    if (!(ins = vsir_program_iterator_insert_before_and_move(it, 3)))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    switch (ref->data_type)
    {
        case VKD3D_SHADER_PARAMETER_DATA_TYPE_FLOAT32:
            vsir_instruction_init_with_params(program, ins, &loc, opcodes[compare_func].float_opcode, 1, 2);
            vsir_src_operand_init_temp_f32(&ins->src[opcodes[compare_func].swap ? 1 : 0], colour_temp);
            vsir_src_operand_init_parameter(&ins->src[opcodes[compare_func].swap ? 0 : 1],
                    VKD3D_SHADER_PARAMETER_NAME_ALPHA_TEST_REF, VSIR_DATA_F32);
            break;

        case VKD3D_SHADER_PARAMETER_DATA_TYPE_UINT32:
            vsir_instruction_init_with_params(program, ins, &loc, opcodes[compare_func].uint_opcode, 1, 2);
            vsir_src_operand_init_temp_u32(&ins->src[opcodes[compare_func].swap ? 1 : 0], colour_temp);
            vsir_src_operand_init_parameter(&ins->src[opcodes[compare_func].swap ? 0 : 1],
                    VKD3D_SHADER_PARAMETER_NAME_ALPHA_TEST_REF, VSIR_DATA_U32);
            break;

        case VKD3D_SHADER_PARAMETER_DATA_TYPE_FLOAT32_VEC4:
            vkd3d_shader_error(message_context, NULL, VKD3D_SHADER_ERROR_VSIR_INVALID_PARAMETER,
                    "Alpha test reference data type must be a single component.");
            return VKD3D_ERROR_INVALID_ARGUMENT;

        default:
            FIXME("Unhandled parameter data type %#x.\n", ref->data_type);
            return VKD3D_ERROR_NOT_IMPLEMENTED;
    }

    vsir_dst_operand_init_ssa_bool(&ins->dst[0], program->ssa_count);
    ins->src[opcodes[compare_func].swap ? 1 : 0].reg.dimension = VSIR_DIMENSION_VEC4;
    ins->src[opcodes[compare_func].swap ? 1 : 0].swizzle = VKD3D_SHADER_SWIZZLE(W, W, W, W);

    ins = vsir_program_iterator_next(it);
    vsir_instruction_init_with_params(program, ins, &loc, VSIR_OP_DISCARD, 0, 1);
    ins->flags = VKD3D_SHADER_CONDITIONAL_OP_Z;
    vsir_src_operand_init_ssa_bool(&ins->src[0], program->ssa_count);

    ++program->ssa_count;

    ins = vsir_program_iterator_next(it);
    vsir_instruction_init_with_params(program, ins, &loc, VSIR_OP_MOV, 1, 1);
    vsir_dst_operand_init(&ins->dst[0], VSIR_REGISTER_OUTPUT, VSIR_DATA_F32, 1);
    ins->dst[0].reg.idx[0].offset = colour_signature_idx;
    ins->dst[0].reg.dimension = VSIR_DIMENSION_VEC4;
    ins->dst[0].write_mask = program->output_signature.elements[colour_signature_idx].mask;
    vsir_src_operand_init_temp_f32(&ins->src[0], colour_temp);
    ins->src[0].reg.dimension = VSIR_DIMENSION_VEC4;
    ins->src[0].swizzle = VKD3D_SHADER_NO_SWIZZLE;

    vsir_program_iterator_next(it);

    return VKD3D_OK;
}

static enum vkd3d_result vsir_program_insert_alpha_test(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct vkd3d_shader_message_context *message_context = ctx->message_context;
    const struct vkd3d_shader_parameter1 *func = NULL, *ref = NULL;
    uint32_t colour_signature_idx, colour_temp = ~0u;
    enum vkd3d_shader_comparison_func compare_func;
    struct vkd3d_shader_instruction *ins;
    int ret;

    if (program->shader_version.type != VKD3D_SHADER_TYPE_PIXEL)
        return VKD3D_OK;

    if (!vsir_signature_find_sysval(&program->output_signature, VKD3D_SHADER_SV_TARGET, 0, &colour_signature_idx)
            || !(program->output_signature.elements[colour_signature_idx].mask & VKD3DSP_WRITEMASK_3))
        return VKD3D_OK;

    if (!(func = vsir_program_get_parameter(program, VKD3D_SHADER_PARAMETER_NAME_ALPHA_TEST_FUNC))
            || !(ref = vsir_program_get_parameter(program, VKD3D_SHADER_PARAMETER_NAME_ALPHA_TEST_REF)))
        return VKD3D_OK;

    if (func->type != VKD3D_SHADER_PARAMETER_TYPE_IMMEDIATE_CONSTANT)
    {
        vkd3d_shader_error(message_context, NULL, VKD3D_SHADER_ERROR_VSIR_NOT_IMPLEMENTED,
                "Unsupported alpha test function parameter type %#x.", func->type);
        return VKD3D_ERROR_NOT_IMPLEMENTED;
    }
    if (func->data_type != VKD3D_SHADER_PARAMETER_DATA_TYPE_UINT32)
    {
        vkd3d_shader_error(message_context, NULL, VKD3D_SHADER_ERROR_VSIR_INVALID_DATA_TYPE,
                "Invalid alpha test function parameter data type %#x.", func->data_type);
        return VKD3D_ERROR_INVALID_ARGUMENT;
    }
    compare_func = func->u.immediate_constant.u.u32;

    if (compare_func == VKD3D_SHADER_COMPARISON_FUNC_ALWAYS)
        return VKD3D_OK;

    /* We're going to be reading from the output, so we need to go
     * through the whole shader and convert it to a temp. */

    if (compare_func != VKD3D_SHADER_COMPARISON_FUNC_NEVER)
        colour_temp = program->temp_count++;

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        if (vsir_instruction_is_dcl(ins))
            continue;

        if (ins->opcode == VSIR_OP_RET)
        {
            if ((ret = insert_alpha_test_before_ret(program, &it, compare_func,
                    ref, colour_signature_idx, colour_temp, message_context)) < 0)
                return ret;
            continue;
        }

        /* No need to convert it if the comparison func is NEVER; we don't
         * read from the output in that case. */
        if (compare_func == VKD3D_SHADER_COMPARISON_FUNC_NEVER)
            continue;

        for (size_t j = 0; j < ins->dst_count; ++j)
        {
            struct vsir_dst_operand *dst = &ins->dst[j];

            /* Note we run after I/O normalization. */
            if (dst->reg.type == VSIR_REGISTER_OUTPUT && dst->reg.idx[0].offset == colour_signature_idx)
            {
                dst->reg.type = VSIR_REGISTER_TEMP;
                dst->reg.idx[0].offset = colour_temp;
            }
        }
    }

    return VKD3D_OK;
}

static enum vkd3d_result insert_clip_planes_before_ret(struct vsir_program *program,
        struct vsir_program_iterator *it, uint32_t mask, uint32_t position_signature_idx,
        uint32_t position_temp, uint32_t low_signature_idx, uint32_t high_signature_idx)
{
    const struct vkd3d_shader_location loc = vsir_program_iterator_current(it)->location;
    struct vkd3d_shader_instruction *ins;
    unsigned int output_idx = 0;

    if (!(ins = vsir_program_iterator_insert_before_and_move(it, vkd3d_popcount(mask) + 1)))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    for (unsigned int i = 0; i < 8; ++i)
    {
        if (!(mask & (1u << i)))
            continue;

        vsir_instruction_init_with_params(program, ins, &loc, VSIR_OP_DP4, 1, 2);
        vsir_src_operand_init_temp_f32v4(&ins->src[0], position_temp);
        vsir_src_operand_init_parameter(&ins->src[1], VKD3D_SHADER_PARAMETER_NAME_CLIP_PLANE_0 + i, VSIR_DATA_F32);
        ins->src[1].swizzle = VKD3D_SHADER_NO_SWIZZLE;
        ins->src[1].reg.dimension = VSIR_DIMENSION_VEC4;

        vsir_dst_operand_init(&ins->dst[0], VSIR_REGISTER_OUTPUT, VSIR_DATA_F32, 1);
        if (output_idx < 4)
            ins->dst[0].reg.idx[0].offset = low_signature_idx;
        else
            ins->dst[0].reg.idx[0].offset = high_signature_idx;
        ins->dst[0].reg.dimension = VSIR_DIMENSION_VEC4;
        ins->dst[0].write_mask = (1u << (output_idx % 4));
        ++output_idx;

        ins = vsir_program_iterator_next(it);
    }

    vsir_instruction_init_with_params(program, ins, &loc, VSIR_OP_MOV, 1, 1);
    vsir_dst_operand_init(&ins->dst[0], VSIR_REGISTER_OUTPUT, VSIR_DATA_F32, 1);
    ins->dst[0].reg.idx[0].offset = position_signature_idx;
    ins->dst[0].reg.dimension = VSIR_DIMENSION_VEC4;
    ins->dst[0].write_mask = program->output_signature.elements[position_signature_idx].mask;
    vsir_src_operand_init_temp_f32(&ins->src[0], position_temp);
    ins->src[0].reg.dimension = VSIR_DIMENSION_VEC4;
    ins->src[0].swizzle = VKD3D_SHADER_NO_SWIZZLE;
    ins = vsir_program_iterator_next(it);

    return VKD3D_OK;
}

static enum vkd3d_result vsir_program_insert_clip_planes(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    unsigned int low_signature_idx = ~0u, high_signature_idx = ~0u;
    struct vsir_signature *signature = &program->output_signature;
    const struct vkd3d_shader_parameter1 *mask_parameter = NULL;
    uint32_t position_signature_idx, position_temp, mask;
    unsigned int plane_count, next_register_index;
    struct vsir_signature_element *clip_element;
    struct vkd3d_shader_instruction *ins;
    int ret;

    if (program->shader_version.type != VKD3D_SHADER_TYPE_VERTEX)
        return VKD3D_OK;

    for (unsigned int i = 0; i < program->parameter_count; ++i)
    {
        const struct vkd3d_shader_parameter1 *parameter = &program->parameters[i];

        if (parameter->name == VKD3D_SHADER_PARAMETER_NAME_CLIP_PLANE_MASK)
            mask_parameter = parameter;
    }

    if (!mask_parameter)
        return VKD3D_OK;

    if (mask_parameter->type != VKD3D_SHADER_PARAMETER_TYPE_IMMEDIATE_CONSTANT)
    {
        vkd3d_shader_error(ctx->message_context, NULL, VKD3D_SHADER_ERROR_VSIR_NOT_IMPLEMENTED,
                "Unsupported clip plane mask parameter type %#x.", mask_parameter->type);
        return VKD3D_ERROR_NOT_IMPLEMENTED;
    }
    if (mask_parameter->data_type != VKD3D_SHADER_PARAMETER_DATA_TYPE_UINT32)
    {
        vkd3d_shader_error(ctx->message_context, NULL, VKD3D_SHADER_ERROR_VSIR_INVALID_DATA_TYPE,
                "Invalid clip plane mask parameter data type %#x.", mask_parameter->data_type);
        return VKD3D_ERROR_INVALID_ARGUMENT;
    }
    mask = mask_parameter->u.immediate_constant.u.u32;

    if (!mask)
        return VKD3D_OK;

    for (unsigned int i = 0; i < signature->element_count; ++i)
    {
        if (signature->elements[i].sysval_semantic == VKD3D_SHADER_SV_CLIP_DISTANCE)
        {
            vkd3d_shader_error(ctx->message_context, &ctx->null_location, VKD3D_SHADER_ERROR_VSIR_INVALID_PARAMETER,
                    "Clip planes cannot be used if the shader writes clip distance.");
            return VKD3D_ERROR_INVALID_ARGUMENT;
        }
    }

    if (!vsir_signature_find_sysval(signature, VKD3D_SHADER_SV_POSITION, 0, &position_signature_idx))
    {
        vkd3d_shader_error(ctx->message_context, &ctx->null_location, VKD3D_SHADER_ERROR_VSIR_MISSING_SEMANTIC,
                "Shader does not write position.");
        return VKD3D_ERROR_INVALID_SHADER;
    }

    /* Append the clip plane signature indices. */

    plane_count = vkd3d_popcount(mask);

    /* Register mask is ignored since we operate after I/O normalisation. */
    next_register_index = vsir_signature_next_location(signature);
    if (!(clip_element = add_signature_element(signature, "SV_ClipDistance", 0,
            vkd3d_write_mask_from_component_count(min(plane_count, 4)), next_register_index, VKD3DSIM_NONE)))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    low_signature_idx = clip_element - signature->elements;
    clip_element->sysval_semantic = VKD3D_SHADER_SV_CLIP_DISTANCE;

    if (plane_count > 4)
    {
        next_register_index = vsir_signature_next_location(signature);
        if (!(clip_element = add_signature_element(signature, "SV_ClipDistance", 1,
                vkd3d_write_mask_from_component_count(plane_count - 4), next_register_index, VKD3DSIM_NONE)))
            return VKD3D_ERROR_OUT_OF_MEMORY;
        high_signature_idx = clip_element - signature->elements;
        clip_element->sysval_semantic = VKD3D_SHADER_SV_CLIP_DISTANCE;
    }

    /* We're going to be reading from the output position, so we need to go
     * through the whole shader and convert it to a temp. */

    position_temp = program->temp_count++;

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        if (vsir_instruction_is_dcl(ins))
            continue;

        if (ins->opcode == VSIR_OP_RET)
        {
            if ((ret = insert_clip_planes_before_ret(program, &it, mask, position_signature_idx,
                    position_temp, low_signature_idx, high_signature_idx)) < 0)
                return ret;
            continue;
        }

        for (size_t j = 0; j < ins->dst_count; ++j)
        {
            struct vsir_dst_operand *dst = &ins->dst[j];

            /* Note we run after I/O normalization. */
            if (dst->reg.type == VSIR_REGISTER_OUTPUT && dst->reg.idx[0].offset == position_signature_idx)
            {
                dst->reg.type = VSIR_REGISTER_TEMP;
                dst->reg.idx[0].offset = position_temp;
            }
        }
    }

    return VKD3D_OK;
}

struct sysval_array_normaliser
{
    struct vsir_transformation_context *ctx;

    /* sysval semantic currently being normalised. */
    enum vkd3d_shader_sysval_semantic sysval_semantic;
    bool output;

    /* Registers used by the sysval elements of the original signature. */
    struct
    {
        unsigned int index;
        unsigned int mask;
    } regs[2];
    unsigned int reg_count;

    /* Index of the signature element created for the new array. */
    unsigned int element_idx;
    /* Indexable temporary reserved to store a copy of the native sysval
     * values for the current phase. If ~0u, the temporary has not been
     * allocated for this phase yet. */
    unsigned int idxtemp_idx;

    enum vkd3d_shader_opcode phase;
};

static enum vkd3d_result sysval_array_normaliser_add_components(
        struct sysval_array_normaliser *normaliser, unsigned int index, unsigned int mask)
{
    unsigned int q;

    for (q = 0; q < normaliser->reg_count; ++q)
    {
        if (index == normaliser->regs[q].index)
            break;
    }

    if (q == normaliser->reg_count)
    {
        if (normaliser->reg_count >= ARRAY_SIZE(normaliser->regs))
        {
            vkd3d_shader_error(normaliser->ctx->message_context,
                    &normaliser->ctx->null_location, VKD3D_SHADER_ERROR_VSIR_INVALID_SIGNATURE,
                    "Sysval semantic %#x elements require more than %zu registers.\n",
                    normaliser->sysval_semantic, ARRAY_SIZE(normaliser->regs));
            return VKD3D_ERROR_INVALID_SHADER;
        }
        normaliser->reg_count += 1;
    }
    normaliser->regs[q].index = index;
    normaliser->regs[q].mask |= mask;

    return VKD3D_OK;
}

static enum vkd3d_result sysval_array_normaliser_init(struct vsir_transformation_context *ctx,
        const char *semantic_name, enum vkd3d_shader_sysval_semantic sysval_semantic,
        bool output, struct sysval_array_normaliser *normaliser)
{
    unsigned int component_count = 0, next_register_index;
    struct vsir_signature_element *element;
    struct vsir_signature *signature;
    enum vkd3d_result res;

    memset(normaliser, 0, sizeof(*normaliser));
    normaliser->ctx = ctx;
    normaliser->sysval_semantic = sysval_semantic;
    normaliser->output = output;
    normaliser->element_idx = ~0u;

    normaliser->phase = VSIR_OP_INVALID;

    signature = output ? &ctx->program->output_signature : &ctx->program->input_signature;

    for (unsigned int i = 0; i < signature->element_count; ++i)
    {
        element = &signature->elements[i];
        if (element->sysval_semantic != sysval_semantic)
            continue;

        for (unsigned int j = 0; j < element->register_count; ++j)
        {
            if ((res = sysval_array_normaliser_add_components(normaliser,
                    element->register_index + j, element->mask)) < 0)
                return res;
        }
    }

    if (!normaliser->reg_count)
        return VKD3D_OK;
    next_register_index = vsir_signature_next_location(signature);
    if (!(element = add_signature_element(signature, semantic_name, next_register_index,
            VKD3DSP_WRITEMASK_0, signature->element_count, element->interpolation_mode)))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    element->sysval_semantic = sysval_semantic;
    for (unsigned int q = 0; q < normaliser->reg_count; ++q)
    {
        component_count += vkd3d_popcount(normaliser->regs[q].mask);
    }
    element->register_count = component_count;
    normaliser->element_idx = signature->element_count - 1;

    return VKD3D_OK;
}

/* For every component 'k' that belongs to an output signature element that
 * has the sysval currently being handled by the sysval_array_normaliser, add
 * the following instruction before the return points of the program:
 *
 *     mov o[k][e].x, x[idxtmp_idx][q].kkkk
 *
 * or in case this is the control point phase of a hull shader:
 *
 *     mov o[k][P][e].x, x[idxtmp_idx][q].kkkk
 *
 * where:
 *     'q' is the index of the register containing 'k' in the normaliser's
 *     internal list.
 *     '.kkkk' is the replicated swizzle that corresponds to component 'k'.
 *     'e' is the new array's signature element index.
 *     'idxtmp_idx' is the index of the indexable temp reserved by the
 *     normaliser.
 *     'P' is the output control point ID.
 */
static enum vkd3d_result sysval_array_normaliser_add_output_copy(
        struct sysval_array_normaliser *normaliser, struct vsir_program_iterator *it)
{
    struct vsir_program *program = normaliser->ctx->program;
    unsigned int output_component_count = 0;
    struct vsir_signature_element *element;
    struct vkd3d_shader_instruction *mov;
    struct vkd3d_shader_location loc;

    if (!normaliser->output)
        return VKD3D_OK;
    if (vsir_opcode_is_fork_or_join_phase(normaliser->phase))
        return VKD3D_OK;
    if (normaliser->idxtemp_idx == ~0u)
        return VKD3D_OK;

    element = &program->output_signature.elements[normaliser->element_idx];
    loc = vsir_program_iterator_current(it)->location;

    for (unsigned int q = 0; q < normaliser->reg_count; ++q)
    {
        for (unsigned int k = 0; k < VKD3D_VEC4_SIZE; ++k)
        {
            struct vsir_src_operand *src;
            struct vsir_dst_operand *dst;

            if (!(normaliser->regs[q].mask & (1u << k)))
                continue;

            if (!(mov = vsir_program_iterator_insert_before_and_move(it, 1)))
                return VKD3D_ERROR_OUT_OF_MEMORY;

            if (!vsir_instruction_init_with_params(program, mov, &loc, VSIR_OP_MOV, 1, 1))
                return VKD3D_ERROR_OUT_OF_MEMORY;

            dst = &mov->dst[0];
            vsir_dst_operand_init(dst, VSIR_REGISTER_OUTPUT, VSIR_DATA_F32, 2);
            dst->reg.idx[0].offset = output_component_count++;
            dst->reg.idx[1].offset = normaliser->element_idx;
            dst->reg.dimension = VSIR_DIMENSION_VEC4;
            dst->write_mask = VKD3DSP_WRITEMASK_0;
            if (program->shader_version.type == VKD3D_SHADER_TYPE_HULL)
            {
                dst->reg.idx_count = 3;
                dst->reg.idx[2] = dst->reg.idx[1];
                if (!(dst->reg.idx[1].rel_addr = vsir_program_create_outpointid_param(program)))
                    return VKD3D_ERROR_OUT_OF_MEMORY;
                dst->reg.idx[1].offset = 0;
            }

            src = &mov->src[0];
            vsir_src_operand_init(src, VSIR_REGISTER_IDXTEMP, VSIR_DATA_F32, 2);
            src->reg.idx[0].offset = normaliser->idxtemp_idx;
            src->reg.idx[1].offset = q;
            src->reg.dimension = VSIR_DIMENSION_VEC4;
            src->swizzle = vsir_swizzle_from_writemask(1u << k);

            vsir_program_iterator_next(it);
        }
    }
    VKD3D_ASSERT(output_component_count == element->register_count);

    return VKD3D_OK;
}

/* For every component 'k' that belongs to an input signature element that has
 * the sysval currently being handled by the sysval_array_normaliser, add the
 * following single instruction at the beginning of the program:
 *
 *     mov x[idxtmp_idx][q].k, v[k][e].x
 *
 * or in case there are multiple input control points, add multiple
 * instructions, one for every one of them 'p':
 *
 *     mov x[idxtmp_idx][p * reg_count + q].k, v[k][p][e].x
 *
 * where:
 *     'q' is the index of the register containing 'k' in the normaliser's
 *     internal list.
 *     '.k' is the write mask that corresponds to component 'k'
 *     'e' is the new array's signature element index.
 *     'idxtmp_idx' is the index of the indexable temp reserved by the
 *    normaliser.
 *     'reg_count' is the number of registers in the normaliser's internal
 *     list.
 *
 * NOTE: This function also does this for components 'k' that belong to an
 * output signature in case the normaliser is handling an output semantic and
 * this is the fork or join phase of a hull shader, where they can be used as
 * source operands. Naturally, 'o' registers are used as source operands on
 * such 'mov' instructions instead of 'v'.
 */
static enum vkd3d_result sysval_array_normaliser_add_input_copy(
        struct sysval_array_normaliser *normaliser, struct vsir_program_iterator *it)
{
    struct vsir_program *program = normaliser->ctx->program;
    struct vsir_signature_element *element;
    struct vkd3d_shader_instruction *mov;
    unsigned int control_point_count;
    struct vkd3d_shader_location loc;

    loc = vsir_program_iterator_current(it)->location;
    if (normaliser->output)
    {
        control_point_count = program->output_control_point_count;
        element = &program->output_signature.elements[normaliser->element_idx];
    }
    else
    {
        control_point_count = program->input_control_point_count;
        element = &program->input_signature.elements[normaliser->element_idx];
    }

    if (!vsir_program_iterator_insert_before_and_move(it, max(1, control_point_count) * element->register_count))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    for (unsigned int p = 0; p < max(1, control_point_count); ++p)
    {
        unsigned int input_component_count = 0;

        for (unsigned int q = 0; q < normaliser->reg_count; ++q)
        {
            for (unsigned int k = 0; k < VKD3D_VEC4_SIZE; ++k)
            {
                struct vsir_src_operand *src;
                struct vsir_dst_operand *dst;

                if (!(normaliser->regs[q].mask & (1u << k)))
                    continue;

                mov = vsir_program_iterator_current(it);
                vsir_instruction_init_with_params(program, mov, &loc, VSIR_OP_MOV, 1, 1);

                dst = &mov->dst[0];
                vsir_dst_operand_init(dst, VSIR_REGISTER_IDXTEMP, VSIR_DATA_F32, 2);
                dst->reg.idx[0].offset = normaliser->idxtemp_idx;
                dst->reg.idx[1].offset = p * normaliser->reg_count + q;
                dst->reg.dimension = VSIR_DIMENSION_VEC4;
                dst->write_mask = 1u << k;

                src = &mov->src[0];
                if (control_point_count)
                {
                    vsir_src_operand_init(src, normaliser->output ? VSIR_REGISTER_OUTPUT : VSIR_REGISTER_INPUT,
                            VSIR_DATA_F32, 3);
                    src->reg.idx[0].offset = input_component_count++;
                    src->reg.idx[1].offset = p;
                    src->reg.idx[2].offset = normaliser->element_idx;
                }
                else
                {
                    vsir_src_operand_init(src, VSIR_REGISTER_INPUT, VSIR_DATA_F32, 2);
                    src->reg.idx[0].offset = input_component_count++;
                    src->reg.idx[1].offset = normaliser->element_idx;
                }
                src->reg.dimension = VSIR_DIMENSION_VEC4;
                src->swizzle = VKD3D_SHADER_SWIZZLE(X, X, X, X);

                vsir_program_iterator_next(it);
            }
        }
        VKD3D_ASSERT(input_component_count == element->register_count);
    }

    return VKD3D_OK;
}

static enum vkd3d_result sysval_array_normaliser_dcl_indexable_temp(
        struct sysval_array_normaliser *normaliser, struct vsir_program_iterator *it, size_t idx)
{
    struct vsir_program *program = normaliser->ctx->program;
    unsigned int register_size = normaliser->reg_count;
    struct vkd3d_shader_instruction *ins;
    unsigned int control_point_count;

    normaliser->idxtemp_idx = idx;
    control_point_count = normaliser->output
            ? program->output_control_point_count : program->input_control_point_count;

    if (control_point_count && (!normaliser->output || vsir_opcode_is_fork_or_join_phase(normaliser->phase)))
        register_size *= program->input_control_point_count;

    if (!(ins = vsir_program_iterator_dcl_indexable_temp_before(
            normaliser->ctx, it, normaliser->idxtemp_idx, register_size)))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    return VKD3D_OK;
}

static bool vsir_program_validate_outpointid_control_point_index(const struct vsir_operand *operand)
{
    const struct vsir_register_index *index;

    if (operand->idx_count < 2)
        return false;

    index = &operand->idx[operand->idx_count - 2];
    if (index->offset)
        return false;
    if (!index->rel_addr || index->rel_addr->reg.type != VSIR_REGISTER_OUTPOINTID)
        return false;
    if (index->rel_addr->reg.idx_count)
        return false;
    return true;
}

/* If a register refers to a signature element of index 'e' that has the
 * sysval being handled by the normaliser, this maps the register as follows:
 *
 *           v[e]  ->  x[idxtmp_idx][q]
 *
 *        v[i][e]  ->  x[idxtmp_idx][i + q]
 *                     on shaders without control points.
 *
 *        v[p][e]  ->  x[idxtmp_idx][p * reg_count + q],
 *                     on shaders with control points.
 *
 *     v[i][p][e]  ->  x[idxtmp_idx][p * reg_count + i + q]
 *                     on shaders with control points.
 *
 *           o[e]  ->  x[idxtmp_idx][q]
 *
 *        o[i][e]  ->  x[idxtmp_idx][i + q]
 *                     on shaders without control points.
 *
 *        o[p][e]  ->  x[idxtmp_idx][p * reg_count + q]
 *                     if on HS fork/join phase, where it is a src.
 *
 *        o[P][e]  ->  x[idxtmp_idx][q]
 *                     if on HS control point phase, where it is a dst.
 *                     P is expected to always be the output control point ID.
 *
 *     o[i][p][e]  ->  x[idxtmp_idx][p * reg_count + i + q]
 *                     if on HS fork/join phase, where it is a src.
 *
 *     o[i][P][e]  ->  x[idxtmp_idx][i + q]
 *                     if on HS control point phase, where it is a dst.
 *                     P is expected to always be the output control point ID.
 *
 * where:
 *     'q' is the index of the register that matches signature element 'e' in
 *     the normaliser's internal list.
 *     'idxtmp_idx' is the index of the indexable temp reserved by the
 *     normaliser.
 *     'reg_count' is the number of registers in the normaliser's internal
 *     list.
 *
 * The swizzle (for source operands) is also combined with the mask of the
 * relevant signature element 'e'.
 */
static enum vkd3d_result sysval_array_normaliser_map_register(struct sysval_array_normaliser *normaliser,
        struct vsir_program_iterator *it, struct vsir_operand *reg, unsigned int *src_swizzle)
{
    struct vsir_program *program = normaliser->ctx->program;
    struct vsir_register_index i_idx = {0}, p_idx = {0};
    unsigned int element_index, control_point_count;
    struct vkd3d_shader_instruction *ssa_ins;
    struct vsir_signature_element *element;
    struct vkd3d_shader_location loc;
    struct vsir_signature *signature;
    unsigned int q;

    loc = vsir_program_iterator_current(it)->location;

    signature = normaliser->output ? &program->output_signature : &program->input_signature;
    control_point_count = normaliser->output ? program->output_control_point_count
            : program->input_control_point_count;

    for (unsigned int i = 0; i < reg->idx_count; ++i)
    {
        if (reg->idx[i].rel_addr)
            sysval_array_normaliser_map_register(normaliser, it,
                    &reg->idx[i].rel_addr->reg, &reg->idx[i].rel_addr->swizzle);
    }

    if (normaliser->output && reg->type != VSIR_REGISTER_OUTPUT)
        return VKD3D_OK;
    if (!normaliser->output && reg->type != VSIR_REGISTER_INPUT)
        return VKD3D_OK;

    element_index = reg->idx[reg->idx_count - 1].offset;
    element = &signature->elements[element_index];
    if (element->sysval_semantic != normaliser->sysval_semantic)
        return VKD3D_OK;

    for (q = 0; q < normaliser->reg_count; ++q)
    {
        if (normaliser->regs[q].index == element->register_index)
            break;
    }
    VKD3D_ASSERT(q < normaliser->reg_count);

    if (normaliser->output && normaliser->phase == VSIR_OP_HS_CONTROL_POINT_PHASE)
    {
        if (!vsir_program_validate_outpointid_control_point_index(reg))
            vkd3d_shader_error(normaliser->ctx->message_context, &loc, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX,
                    "Control point index of output source operand is not OUTPOINTID.\n");
    }

    if (control_point_count)
    {
        if (reg->idx_count == 3)
        {
            i_idx = reg->idx[0];
            p_idx = reg->idx[1];
        }
        else
        {
            p_idx = reg->idx[0];
        }
    }
    else if (reg->idx_count == 2)
    {
        i_idx = reg->idx[0];
    }

    reg->type = VSIR_REGISTER_IDXTEMP;
    reg->idx[0].offset = normaliser->idxtemp_idx;
    reg->idx[0].rel_addr = NULL;
    reg->idx_count = 2;

    if (p_idx.rel_addr && !(normaliser->output && normaliser->phase == VSIR_OP_HS_CONTROL_POINT_PHASE))
    {
        if (!(ssa_ins = vsir_program_iterator_insert_before_and_move(it, 1 + !!i_idx.rel_addr)))
            return VKD3D_ERROR_OUT_OF_MEMORY;

        if (!vsir_instruction_init_with_params(program, ssa_ins, &loc, VSIR_OP_IMUL_LOW, 1, 2))
            return VKD3D_ERROR_OUT_OF_MEMORY;

        vsir_operand_init(&ssa_ins->dst[0].reg, VSIR_REGISTER_SSA, VSIR_DATA_U32, 1);
        ssa_ins->dst[0].reg.idx[0].offset = program->ssa_count++;
        ssa_ins->dst[0].reg.dimension = VSIR_DIMENSION_VEC4;
        ssa_ins->dst[0].write_mask = VKD3DSP_WRITEMASK_0;
        ssa_ins->src[0] = *p_idx.rel_addr;
        vsir_src_operand_init_const_u32(&ssa_ins->src[1], normaliser->reg_count);

        if (i_idx.rel_addr)
        {
            ssa_ins = vsir_program_iterator_next(it);
            if (!vsir_instruction_init_with_params(program, ssa_ins, &loc, VSIR_OP_ADD, 1, 2))
                return VKD3D_ERROR_OUT_OF_MEMORY;

            vsir_operand_init(&ssa_ins->dst[0].reg, VSIR_REGISTER_SSA, VSIR_DATA_U32, 1);
            ssa_ins->dst[0].reg.idx[0].offset = program->ssa_count++;
            ssa_ins->dst[0].reg.dimension = VSIR_DIMENSION_VEC4;
            ssa_ins->dst[0].write_mask = VKD3DSP_WRITEMASK_0;
            vsir_operand_init(&ssa_ins->src[0].reg, VSIR_REGISTER_SSA, VSIR_DATA_U32, 1);
            ssa_ins->src[0].reg.idx[0].offset = program->ssa_count - 2;
            ssa_ins->src[1] = *i_idx.rel_addr;
        }

        vsir_program_iterator_next(it);

        reg->idx[1].offset = normaliser->reg_count * p_idx.offset + i_idx.offset + q;
        if (!(reg->idx[1].rel_addr = vsir_program_get_src_operands(program, 1)))
            return VKD3D_ERROR_OUT_OF_MEMORY;
        vsir_operand_init(&reg->idx[1].rel_addr->reg, VSIR_REGISTER_SSA, VSIR_DATA_U32, 1);
        reg->idx[1].rel_addr->reg.idx[0].offset = program->ssa_count - 1;
        reg->idx[1].rel_addr->reg.dimension = VSIR_DIMENSION_VEC4;
        reg->idx[1].rel_addr->swizzle = VKD3D_SHADER_SWIZZLE_X;
        reg->idx[1].rel_addr->modifiers = 0;
    }
    else
    {
        reg->idx[1].offset = normaliser->reg_count * p_idx.offset + i_idx.offset + q;
        reg->idx[1].rel_addr = NULL;
        if (i_idx.rel_addr)
        {
            if (!(reg->idx[1].rel_addr = vsir_program_get_src_operands(program, 1)))
                return VKD3D_ERROR_OUT_OF_MEMORY;
            *reg->idx[1].rel_addr = *i_idx.rel_addr;
        }
    }

    if (src_swizzle)
        *src_swizzle = vsir_combine_swizzles(vsir_swizzle_from_writemask(element->mask), *src_swizzle);

    return VKD3D_OK;
}

static enum vkd3d_result sysval_array_normaliser_map_instruction(
        struct sysval_array_normaliser *normaliser, struct vsir_program_iterator *it)
{
    struct vkd3d_shader_instruction *ins = vsir_program_iterator_current(it);
    unsigned int src_count, dst_count;
    enum vkd3d_result res;

    if (vsir_instruction_is_dcl(ins))
        return VKD3D_OK;

    dst_count = ins->dst_count;
    src_count = ins->src_count;

    for (unsigned int k = 0; k < dst_count; ++k)
    {
        ins = vsir_program_iterator_current(it);
        if ((res = sysval_array_normaliser_map_register(normaliser, it, &ins->dst[k].reg, NULL)))
            return res;
    }

    for (unsigned int k = 0; k < src_count; ++k)
    {
        ins = vsir_program_iterator_current(it);
        if ((res = sysval_array_normaliser_map_register(normaliser, it, &ins->src[k].reg, &ins->src[k].swizzle)))
            return res;
    }

    return VKD3D_OK;
}

static void vsir_operand_remove_signature_element(struct vsir_operand *reg,
        enum vsir_register_type type, unsigned int index)
{
    unsigned int current_idx;

    for (unsigned int i = 0; i < reg->idx_count; ++i)
    {
        if (reg->idx[i].rel_addr)
            vsir_operand_remove_signature_element(&reg->idx[i].rel_addr->reg, type, index);
    }

    if (reg->type != type)
        return;

    VKD3D_ASSERT(!reg->idx[reg->idx_count - 1].rel_addr);
    current_idx = reg->idx[reg->idx_count - 1].offset;
    VKD3D_ASSERT(current_idx != index);
    if (current_idx > index)
        --reg->idx[reg->idx_count - 1].offset;
}

static void vsir_program_remove_signature_element(struct vsir_program *program,
        enum vsir_register_type type, unsigned int index)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct vkd3d_shader_instruction *ins;
    struct vsir_signature *signature;

    switch (type)
    {
        case VSIR_REGISTER_INPUT:
            signature = &program->input_signature;
            break;
        case VSIR_REGISTER_OUTPUT:
            signature = &program->output_signature;
            break;
        case VSIR_REGISTER_PATCHCONST:
            signature = &program->patch_constant_signature;
            break;
        default:
            vkd3d_unreachable();
    }

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        if (vsir_instruction_is_dcl(ins))
            continue;
        for (unsigned int i = 0; i < ins->dst_count; ++i)
            vsir_operand_remove_signature_element(&ins->dst[i].reg, type, index);
        for (unsigned int i = 0; i < ins->src_count; ++i)
            vsir_operand_remove_signature_element(&ins->src[i].reg, type, index);
    }

    vsir_signature_element_cleanup(&signature->elements[index]);
    memmove(&signature->elements[index], &signature->elements[index + 1],
            sizeof(*signature->elements) * (signature->element_count - 1 - index));
    --signature->element_count;
}

static void sysval_array_normaliser_remove_old_signature_elements(struct sysval_array_normaliser *normaliser)
{
    struct vsir_program *program = normaliser->ctx->program;
    struct vsir_signature_element *element;
    struct vsir_signature *signature;
    enum vsir_register_type type;

    signature = normaliser->output ? &program->output_signature : &program->input_signature;
    type = normaliser->output ? VSIR_REGISTER_OUTPUT : VSIR_REGISTER_INPUT;

    for (int i = signature->element_count - 2; i >= 0; --i)
    {
        element = &signature->elements[i];
        if (element->sysval_semantic != normaliser->sysval_semantic)
            continue;
        TRACE("Removing %s signature element index %u.\n", normaliser->output ? "output" : "input", i);
        vsir_program_remove_signature_element(program, type, i);
    }
}

static enum vkd3d_result vsir_program_normalise_sysval_array(struct vsir_transformation_context *ctx,
        const char *semantic_name, enum vkd3d_shader_sysval_semantic sysval_semantic, bool output)
{
    struct vsir_program *program = ctx->program;
    struct sysval_array_normaliser normaliser;
    struct vkd3d_shader_instruction *ins;
    struct vsir_program_iterator it;
    bool declarations = true;
    enum vkd3d_result res;

    if ((res = sysval_array_normaliser_init(ctx, semantic_name, sysval_semantic, output, &normaliser)) < 0)
        return res;

    if (!normaliser.reg_count)
        return VKD3D_OK;

    if (!output && program->shader_version.type == VKD3D_SHADER_TYPE_VERTEX)
        return VKD3D_OK;

    it = vsir_program_iterator(&program->instructions);
    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        if (ins->opcode == VSIR_OP_HS_DECLS || ins->opcode == VSIR_OP_HS_CONTROL_POINT_PHASE
                || ins->opcode == VSIR_OP_HS_FORK_PHASE || ins->opcode == VSIR_OP_HS_JOIN_PHASE)
        {
            normaliser.phase = ins->opcode;
            declarations = true;
            continue;
        }

        if (declarations && !vsir_instruction_is_dcl(ins) && ins->opcode != VSIR_OP_NOP)
        {
            unsigned int idxtemp_idx = vsir_program_get_idxtemp_count(program);

            declarations = false;

            if ((res = sysval_array_normaliser_dcl_indexable_temp(&normaliser, &it, idxtemp_idx)) < 0)
                return res;

            if (vsir_program_iterator_current(&it)->opcode == VSIR_OP_LABEL)
                ins = vsir_program_iterator_next(&it);

            if ((!output || vsir_opcode_is_fork_or_join_phase(normaliser.phase))
                    && (res = sysval_array_normaliser_add_input_copy(&normaliser, &it)) < 0)
                return res;

            ins = vsir_program_iterator_current(&it);
        }

        if (!declarations)
        {
            if (ins->opcode == VSIR_OP_RET || ins->opcode == VSIR_OP_EMIT || ins->opcode == VSIR_OP_EMIT_STREAM)
            {
                if ((output && !vsir_opcode_is_fork_or_join_phase(normaliser.phase))
                        && (res = sysval_array_normaliser_add_output_copy(&normaliser, &it)) < 0)
                    return res;
            }
            else
            {
                if ((res = sysval_array_normaliser_map_instruction(&normaliser, &it)) < 0)
                    return res;
            }
        }
    }
    VKD3D_ASSERT(!declarations);
    sysval_array_normaliser_remove_old_signature_elements(&normaliser);

    return VKD3D_OK;
}

/* This pass transform clip/cull system values from the Direct3D convention of
 * 2 4-component registers, into the SPIR-V/GLSL convention of 8-element
 * scalar float arrays. */
static enum vkd3d_result vsir_program_normalise_clip_cull(
        struct vsir_program *program, struct vsir_transformation_context *ctx)
{
    enum vkd3d_result res;

    if ((res = vsir_program_normalise_sysval_array(ctx, "SV_ClipDistance", VKD3D_SHADER_SV_CLIP_DISTANCE, false)) < 0)
        return res;
    if ((res = vsir_program_normalise_sysval_array(ctx, "SV_ClipDistance", VKD3D_SHADER_SV_CLIP_DISTANCE, true)) < 0)
        return res;
    if ((res = vsir_program_normalise_sysval_array(ctx, "SV_CullDistance", VKD3D_SHADER_SV_CULL_DISTANCE, false)) < 0)
        return res;
    if ((res = vsir_program_normalise_sysval_array(ctx, "SV_CullDistance", VKD3D_SHADER_SV_CULL_DISTANCE, true)) < 0)
        return res;

    program->normalisation_flags.normalised_clip_cull_arrays = true;

    return VKD3D_OK;
}

static bool is_pre_rasterization_shader(enum vkd3d_shader_type type)
{
    return type == VKD3D_SHADER_TYPE_VERTEX
            || type == VKD3D_SHADER_TYPE_HULL
            || type == VKD3D_SHADER_TYPE_DOMAIN
            || type == VKD3D_SHADER_TYPE_GEOMETRY;
}

static enum vkd3d_result insert_point_size_before_ret(struct vsir_program *program,
        struct vsir_program_iterator *it)
{
    const struct vkd3d_shader_location loc = vsir_program_iterator_current(it)->location;
    struct vkd3d_shader_instruction *ins;

    if (!(ins = vsir_program_iterator_insert_before_and_move(it, 1)))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    vsir_instruction_init_with_params(program, ins, &loc, VSIR_OP_MOV, 1, 1);
    vsir_dst_operand_init(&ins->dst[0], VSIR_REGISTER_OUT_POINT_SIZE, VSIR_DATA_F32, 0);
    vsir_src_operand_init_parameter(&ins->src[0], VKD3D_SHADER_PARAMETER_NAME_POINT_SIZE, VSIR_DATA_F32);
    ins = vsir_program_iterator_next(it);

    return VKD3D_OK;
}

static enum vkd3d_result vsir_program_insert_point_size(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    const struct vkd3d_shader_parameter1 *size_parameter = NULL;
    struct vkd3d_shader_instruction *ins;

    if (program->has_point_size)
        return VKD3D_OK;

    if (!is_pre_rasterization_shader(program->shader_version.type))
        return VKD3D_OK;

    for (unsigned int i = 0; i < program->parameter_count; ++i)
    {
        const struct vkd3d_shader_parameter1 *parameter = &program->parameters[i];

        if (parameter->name == VKD3D_SHADER_PARAMETER_NAME_POINT_SIZE)
            size_parameter = parameter;
    }

    if (!size_parameter)
        return VKD3D_OK;

    if (size_parameter->data_type != VKD3D_SHADER_PARAMETER_DATA_TYPE_FLOAT32)
    {
        vkd3d_shader_error(ctx->message_context, NULL, VKD3D_SHADER_ERROR_VSIR_INVALID_DATA_TYPE,
                "Invalid point size parameter data type %#x.", size_parameter->data_type);
        return VKD3D_ERROR_INVALID_ARGUMENT;
    }

    program->has_point_size = true;

    /* Append a point size write before each ret. */
    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        if (ins->opcode == VSIR_OP_RET)
        {
            int ret;

            if ((ret = insert_point_size_before_ret(program, &it)) < 0)
                return ret;
        }
    }

    return VKD3D_OK;
}

static enum vkd3d_result vsir_program_insert_point_size_clamp(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    const struct vkd3d_shader_parameter1 *min_parameter = NULL, *max_parameter = NULL;
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct vkd3d_shader_instruction *ins;

    if (!program->has_point_size)
        return VKD3D_OK;

    if (!is_pre_rasterization_shader(program->shader_version.type))
        return VKD3D_OK;

    for (unsigned int i = 0; i < program->parameter_count; ++i)
    {
        const struct vkd3d_shader_parameter1 *parameter = &program->parameters[i];

        if (parameter->name == VKD3D_SHADER_PARAMETER_NAME_POINT_SIZE_MIN)
            min_parameter = parameter;
        else if (parameter->name == VKD3D_SHADER_PARAMETER_NAME_POINT_SIZE_MAX)
            max_parameter = parameter;
    }

    if (!min_parameter && !max_parameter)
        return VKD3D_OK;

    if (min_parameter && min_parameter->data_type != VKD3D_SHADER_PARAMETER_DATA_TYPE_FLOAT32)
    {
        vkd3d_shader_error(ctx->message_context, NULL, VKD3D_SHADER_ERROR_VSIR_INVALID_DATA_TYPE,
                "Invalid minimum point size parameter data type %#x.", min_parameter->data_type);
        return VKD3D_ERROR_INVALID_ARGUMENT;
    }

    if (max_parameter && max_parameter->data_type != VKD3D_SHADER_PARAMETER_DATA_TYPE_FLOAT32)
    {
        vkd3d_shader_error(ctx->message_context, NULL, VKD3D_SHADER_ERROR_VSIR_INVALID_DATA_TYPE,
                "Invalid maximum point size parameter data type %#x.", max_parameter->data_type);
        return VKD3D_ERROR_INVALID_ARGUMENT;
    }

    /* Replace writes to the point size by inserting a clamp before each write. */

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        const struct vkd3d_shader_location *loc;
        unsigned int ssa_value;
        bool clamp = false;

        if (vsir_instruction_is_dcl(ins))
            continue;

        for (size_t j = 0; j < ins->dst_count; ++j)
        {
            struct vsir_dst_operand *dst = &ins->dst[j];

            /* Note we run after I/O normalization. */
            if (dst->reg.type == VSIR_REGISTER_OUT_POINT_SIZE)
            {
                vsir_dst_operand_init_ssa_f32(dst, program->ssa_count);
                ssa_value = program->ssa_count++;
                clamp = true;
            }
        }

        if (!clamp)
            continue;

        if (!vsir_program_iterator_insert_after(&it, !!min_parameter + !!max_parameter))
            return VKD3D_ERROR_OUT_OF_MEMORY;

        loc = &vsir_program_iterator_current(&it)->location;
        ins = vsir_program_iterator_next(&it);

        if (min_parameter)
        {
            vsir_instruction_init_with_params(program, ins, loc, VSIR_OP_MAX, 1, 2);
            vsir_src_operand_init_ssa_f32(&ins->src[0], ssa_value);
            vsir_src_operand_init_parameter(&ins->src[1], VKD3D_SHADER_PARAMETER_NAME_POINT_SIZE_MIN, VSIR_DATA_F32);
            if (max_parameter)
            {
                vsir_dst_operand_init_ssa_f32(&ins->dst[0], program->ssa_count);
                ssa_value = program->ssa_count++;
            }
            else
            {
                vsir_dst_operand_init(&ins->dst[0], VSIR_REGISTER_OUT_POINT_SIZE, VSIR_DATA_F32, 0);
            }
            ins = vsir_program_iterator_next(&it);
        }

        if (max_parameter)
        {
            vsir_instruction_init_with_params(program, ins, loc, VSIR_OP_MIN, 1, 2);
            vsir_src_operand_init_ssa_f32(&ins->src[0], ssa_value);
            vsir_src_operand_init_parameter(&ins->src[1], VKD3D_SHADER_PARAMETER_NAME_POINT_SIZE_MAX, VSIR_DATA_F32);
            vsir_dst_operand_init(&ins->dst[0], VSIR_REGISTER_OUT_POINT_SIZE, VSIR_DATA_F32, 0);
            ins = vsir_program_iterator_next(&it);
        }
    }

    return VKD3D_OK;
}

static bool has_texcoord_signature_element(const struct vsir_signature *signature)
{
    for (size_t i = 0; i < signature->element_count; ++i)
    {
        if (!ascii_strcasecmp(signature->elements[i].semantic_name, "TEXCOORD"))
            return true;
    }
    return false;
}

/* Returns true if replacement was done. */
static bool replace_texcoord_with_point_coord(struct vsir_program *program,
        struct vsir_src_operand *src, unsigned int coord_temp)
{
    const struct vsir_signature_element *e;
    uint32_t prev_swizzle = src->swizzle;

    /* The input semantic may have a nontrivial mask, which we need to
     * correct for. E.g. if the mask is .yz, and we read from .y, that needs
     * to become .x. */
    static const uint32_t inverse_swizzles[16] =
    {
        /* Use _ for "undefined" components, for clarity. */
#define VKD3D_SHADER_SWIZZLE__ VKD3D_SHADER_SWIZZLE_X
        0,
        /* .x    */ VKD3D_SHADER_SWIZZLE(X, _, _, _),
        /* .y    */ VKD3D_SHADER_SWIZZLE(_, X, _, _),
        /* .xy   */ VKD3D_SHADER_SWIZZLE(X, Y, _, _),
        /* .z    */ VKD3D_SHADER_SWIZZLE(_, _, X, _),
        /* .xz   */ VKD3D_SHADER_SWIZZLE(X, _, Y, _),
        /* .yz   */ VKD3D_SHADER_SWIZZLE(_, X, Y, _),
        /* .xyz  */ VKD3D_SHADER_SWIZZLE(X, Y, Z, _),
        /* .w    */ VKD3D_SHADER_SWIZZLE(_, _, _, X),
        /* .xw   */ VKD3D_SHADER_SWIZZLE(X, _, _, Y),
        /* .yw   */ VKD3D_SHADER_SWIZZLE(_, X, _, Y),
        /* .xyw  */ VKD3D_SHADER_SWIZZLE(X, Y, _, Z),
        /* .zw   */ VKD3D_SHADER_SWIZZLE(_, _, X, Y),
        /* .xzw  */ VKD3D_SHADER_SWIZZLE(X, _, Y, Z),
        /* .yzw  */ VKD3D_SHADER_SWIZZLE(_, X, Y, Z),
        /* .xyzw */ VKD3D_SHADER_SWIZZLE(X, Y, Z, W),
#undef VKD3D_SHADER_SWIZZLE__
    };

    if (src->reg.type != VSIR_REGISTER_INPUT)
        return false;
    e = &program->input_signature.elements[src->reg.idx[0].offset];

    if (ascii_strcasecmp(e->semantic_name, "TEXCOORD"))
        return false;

    src->reg.type = VSIR_REGISTER_TEMP;
    src->reg.idx[0].offset = coord_temp;

    /* If the mask is already contiguous and zero-based, no need to remap
     * the swizzle. */
    if (!(e->mask & (e->mask + 1)))
        return true;

    src->swizzle = 0;
    for (unsigned int i = 0; i < 4; ++i)
    {
        src->swizzle |= vsir_swizzle_get_component(inverse_swizzles[e->mask],
                vsir_swizzle_get_component(prev_swizzle, i)) << VKD3D_SHADER_SWIZZLE_SHIFT(i);
    }

    return true;
}

static enum vkd3d_result vsir_program_insert_point_coord(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions), it2;
    const struct vkd3d_shader_parameter1 *sprite_parameter = NULL;
    struct vkd3d_shader_location loc = ctx->null_location;
    struct vkd3d_shader_instruction *ins;
    bool used_texcoord = false;
    unsigned int coord_temp;
    size_t i;

    if (program->shader_version.type != VKD3D_SHADER_TYPE_PIXEL)
        return VKD3D_OK;

    for (i = 0; i < program->parameter_count; ++i)
    {
        const struct vkd3d_shader_parameter1 *parameter = &program->parameters[i];

        if (parameter->name == VKD3D_SHADER_PARAMETER_NAME_POINT_SPRITE)
            sprite_parameter = parameter;
    }

    if (!sprite_parameter)
        return VKD3D_OK;

    if (sprite_parameter->type != VKD3D_SHADER_PARAMETER_TYPE_IMMEDIATE_CONSTANT)
    {
        vkd3d_shader_error(ctx->message_context, NULL, VKD3D_SHADER_ERROR_VSIR_NOT_IMPLEMENTED,
                "Unsupported point sprite parameter type %#x.", sprite_parameter->type);
        return VKD3D_ERROR_NOT_IMPLEMENTED;
    }
    if (sprite_parameter->data_type != VKD3D_SHADER_PARAMETER_DATA_TYPE_UINT32)
    {
        vkd3d_shader_error(ctx->message_context, NULL, VKD3D_SHADER_ERROR_VSIR_INVALID_DATA_TYPE,
                "Invalid point sprite parameter data type %#x.", sprite_parameter->data_type);
        return VKD3D_ERROR_INVALID_ARGUMENT;
    }
    if (!sprite_parameter->u.immediate_constant.u.u32)
        return VKD3D_OK;

    if (!has_texcoord_signature_element(&program->input_signature))
        return VKD3D_OK;

    /* VSIR_REGISTER_POINTCOORD is a two-component value; fill the remaining
     * two components with zeroes. */
    coord_temp = program->temp_count++;

    /* Construct the new temp after all LABEL, DCL, and NOP instructions.
     * We need to skip NOP instructions because they might result from removed
     * DCLs, and there could still be DCLs after NOPs. */
    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        if (!vsir_instruction_is_dcl(ins) && ins->opcode != VSIR_OP_LABEL && ins->opcode != VSIR_OP_NOP)
        {
            loc = ins->location;
            break;
        }
    }

    it2 = it;
    /* Replace each texcoord read with a read from the point coord. */
    for (; ins; ins = vsir_program_iterator_next(&it2))
    {
        if (vsir_instruction_is_dcl(ins))
            continue;

        for (unsigned int j = 0; j < ins->src_count; ++j)
        {
            used_texcoord |= replace_texcoord_with_point_coord(program, &ins->src[j], coord_temp);

            for (unsigned int k = 0; k < ins->src[j].reg.idx_count; ++k)
            {
                if (ins->src[j].reg.idx[k].rel_addr)
                    used_texcoord |= replace_texcoord_with_point_coord(program,
                            ins->src[j].reg.idx[k].rel_addr, coord_temp);
            }
        }

        for (unsigned int j = 0; j < ins->dst_count; ++j)
        {
            for (unsigned int k = 0; k < ins->dst[j].reg.idx_count; ++k)
            {
                if (ins->dst[j].reg.idx[k].rel_addr)
                    used_texcoord |= replace_texcoord_with_point_coord(program,
                            ins->dst[j].reg.idx[k].rel_addr, coord_temp);
            }
        }
    }

    if (used_texcoord)
    {
        if (!(ins = vsir_program_iterator_insert_before_and_move(&it, 2)))
            return VKD3D_ERROR_OUT_OF_MEMORY;

        vsir_instruction_init_with_params(program, ins, &loc, VSIR_OP_MOV, 1, 1);
        vsir_dst_operand_init_temp_f32v4(&ins->dst[0], coord_temp);
        ins->dst[0].write_mask = VKD3DSP_WRITEMASK_0 | VKD3DSP_WRITEMASK_1;
        vsir_src_operand_init(&ins->src[0], VSIR_REGISTER_POINT_COORD, VSIR_DATA_F32, 0);
        ins->src[0].reg.dimension = VSIR_DIMENSION_VEC4;
        ins->src[0].swizzle = VKD3D_SHADER_NO_SWIZZLE;
        ins = vsir_program_iterator_next(&it);

        vsir_instruction_init_with_params(program, ins, &loc, VSIR_OP_MOV, 1, 1);
        vsir_dst_operand_init_temp_f32v4(&ins->dst[0], coord_temp);
        ins->dst[0].write_mask = VKD3DSP_WRITEMASK_2 | VKD3DSP_WRITEMASK_3;
        vsir_src_operand_init(&ins->src[0], VSIR_REGISTER_IMMCONST, VSIR_DATA_F32, 0);
        ins->src[0].reg.dimension = VSIR_DIMENSION_VEC4;
        ins->src[0].swizzle = VKD3D_SHADER_NO_SWIZZLE;
        vsir_program_iterator_next(&it);

        program->has_point_coord = true;
    }

    return VKD3D_OK;
}

static enum vkd3d_result vsir_program_add_fog_input(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    struct vsir_signature *signature = &program->input_signature;
    struct vsir_signature_element *e;
    uint32_t register_idx = 0;

    if (program->shader_version.type != VKD3D_SHADER_TYPE_PIXEL)
        return VKD3D_OK;

    if (!vsir_program_get_parameter(program, VKD3D_SHADER_PARAMETER_NAME_FOG_FRAGMENT_MODE))
        return VKD3D_OK;

    /* We could check the value and skip this if NONE, but chances are if a
     * user specifies the fog fragment mode as a parameter, they'll want to
     * enable it dynamically. Always specifying it (and hence always outputting
     * it from the VS) avoids an extra VS variant. */

    if (vsir_signature_find_element_by_name(signature, "FOG", 0))
        return VKD3D_OK;

    for (unsigned int i = 0; i < signature->element_count; ++i)
    {
        e = &signature->elements[i];
        register_idx = max(register_idx, e->register_index + e->register_count);
    }

    if (!add_signature_element(signature, "FOG", 0, VKD3DSP_WRITEMASK_0, register_idx, VKD3DSIM_LINEAR))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    return VKD3D_OK;
}

static enum vkd3d_result insert_fragment_fog_before_ret(struct vsir_program *program,
        struct vsir_program_iterator *it, enum vkd3d_shader_fog_fragment_mode mode, uint32_t fog_signature_idx,
        uint32_t colour_signature_idx, uint32_t colour_temp, struct vkd3d_shader_message_context *message_context)
{
    struct vkd3d_shader_instruction *ins = vsir_program_iterator_current(it);
    struct vkd3d_shader_location loc = ins->location;
    uint32_t ssa_factor = program->ssa_count++;
    uint32_t ssa_temp, ssa_temp2, ssa_temp3;

    switch (mode)
    {
        case VKD3D_SHADER_FOG_FRAGMENT_LINEAR:
            /* We generate the following code:
             *
             * neg sr0, vFOG.x
             * add sr1, FOG_END, sr0
             * mul srFACTOR, sr1, FOG_SCALE
             */
            if (!(ins = vsir_program_iterator_insert_before_and_move(it, 7)))
                return VKD3D_ERROR_OUT_OF_MEMORY;

            ssa_temp = program->ssa_count++;
            ssa_temp2 = program->ssa_count++;

            vsir_instruction_init_with_params(program, ins, &loc, VSIR_OP_NEG, 1, 1);
            vsir_dst_operand_init_ssa_f32(&ins->dst[0], ssa_temp);
            vsir_src_operand_init(&ins->src[0], VSIR_REGISTER_INPUT, VSIR_DATA_F32, 1);
            ins->src[0].reg.idx[0].offset = fog_signature_idx;
            ins->src[0].reg.dimension = VSIR_DIMENSION_VEC4;
            ins->src[0].swizzle = VKD3D_SHADER_SWIZZLE(X, X, X, X);
            ins = vsir_program_iterator_next(it);

            vsir_instruction_init_with_params(program, ins, &loc, VSIR_OP_ADD, 1, 2);
            vsir_dst_operand_init_ssa_f32(&ins->dst[0], ssa_temp2);
            vsir_src_operand_init_parameter(&ins->src[0], VKD3D_SHADER_PARAMETER_NAME_FOG_END, VSIR_DATA_F32);
            vsir_src_operand_init_ssa_f32(&ins->src[1], ssa_temp);
            ins = vsir_program_iterator_next(it);

            vsir_instruction_init_with_params(program, ins, &loc, VSIR_OP_MUL, 1, 2);
            vsir_dst_operand_init_ssa_f32(&ins->dst[0], ssa_factor);
            vsir_src_operand_init_ssa_f32(&ins->src[0], ssa_temp2);
            vsir_src_operand_init_parameter(&ins->src[1], VKD3D_SHADER_PARAMETER_NAME_FOG_SCALE, VSIR_DATA_F32);
            ins = vsir_program_iterator_next(it);

            break;

        case VKD3D_SHADER_FOG_FRAGMENT_EXP:
            /* We generate the following code:
             *
             * mul sr0, FOG_SCALE, vFOG.x
             * neg sr1, sr0
             * exp srFACTOR, sr1
             */
            if (!(ins = vsir_program_iterator_insert_before_and_move(it, 7)))
                return VKD3D_ERROR_OUT_OF_MEMORY;

            ssa_temp = program->ssa_count++;
            ssa_temp2 = program->ssa_count++;

            vsir_instruction_init_with_params(program, ins, &loc, VSIR_OP_MUL, 1, 2);
            vsir_dst_operand_init_ssa_f32(&ins->dst[0], ssa_temp);
            vsir_src_operand_init_parameter(&ins->src[0], VKD3D_SHADER_PARAMETER_NAME_FOG_SCALE, VSIR_DATA_F32);
            vsir_src_operand_init(&ins->src[1], VSIR_REGISTER_INPUT, VSIR_DATA_F32, 1);
            ins->src[1].reg.idx[0].offset = fog_signature_idx;
            ins->src[1].reg.dimension = VSIR_DIMENSION_VEC4;
            ins->src[1].swizzle = VKD3D_SHADER_SWIZZLE(X, X, X, X);
            ins = vsir_program_iterator_next(it);

            vsir_instruction_init_with_params(program, ins, &loc, VSIR_OP_NEG, 1, 1);
            vsir_dst_operand_init_ssa_f32(&ins->dst[0], ssa_temp2);
            vsir_src_operand_init_ssa_f32(&ins->src[0], ssa_temp);
            ins = vsir_program_iterator_next(it);

            vsir_instruction_init_with_params(program, ins, &loc, VSIR_OP_EXP, 1, 1);
            vsir_dst_operand_init_ssa_f32(&ins->dst[0], ssa_factor);
            vsir_src_operand_init_ssa_f32(&ins->src[0], ssa_temp2);
            ins = vsir_program_iterator_next(it);
            break;

        case VKD3D_SHADER_FOG_FRAGMENT_EXP2:
            /* We generate the following code:
             *
             * mul sr0, FOG_SCALE, vFOG.x
             * mul sr1, sr0, sr0
             * neg sr2, sr1
             * exp srFACTOR, sr2
             */
            if (!(ins = vsir_program_iterator_insert_before_and_move(it, 8)))
                return VKD3D_ERROR_OUT_OF_MEMORY;

            ssa_temp = program->ssa_count++;
            ssa_temp2 = program->ssa_count++;
            ssa_temp3 = program->ssa_count++;

            vsir_instruction_init_with_params(program, ins, &loc, VSIR_OP_MUL, 1, 2);
            vsir_dst_operand_init_ssa_f32(&ins->dst[0], ssa_temp);
            vsir_src_operand_init_parameter(&ins->src[0], VKD3D_SHADER_PARAMETER_NAME_FOG_SCALE, VSIR_DATA_F32);
            vsir_src_operand_init(&ins->src[1], VSIR_REGISTER_INPUT, VSIR_DATA_F32, 1);
            ins->src[1].reg.idx[0].offset = fog_signature_idx;
            ins->src[1].reg.dimension = VSIR_DIMENSION_VEC4;
            ins->src[1].swizzle = VKD3D_SHADER_SWIZZLE(X, X, X, X);
            ins = vsir_program_iterator_next(it);

            vsir_instruction_init_with_params(program, ins, &loc, VSIR_OP_MUL, 1, 2);
            vsir_dst_operand_init_ssa_f32(&ins->dst[0], ssa_temp2);
            vsir_src_operand_init_ssa_f32(&ins->src[0], ssa_temp);
            vsir_src_operand_init_ssa_f32(&ins->src[1], ssa_temp);
            ins = vsir_program_iterator_next(it);

            vsir_instruction_init_with_params(program, ins, &loc, VSIR_OP_NEG, 1, 1);
            vsir_dst_operand_init_ssa_f32(&ins->dst[0], ssa_temp3);
            vsir_src_operand_init_ssa_f32(&ins->src[0], ssa_temp2);
            ins = vsir_program_iterator_next(it);

            vsir_instruction_init_with_params(program, ins, &loc, VSIR_OP_EXP, 1, 1);
            vsir_dst_operand_init_ssa_f32(&ins->dst[0], ssa_factor);
            vsir_src_operand_init_ssa_f32(&ins->src[0], ssa_temp3);
            ins = vsir_program_iterator_next(it);
            break;

        default:
            vkd3d_unreachable();
    }

    /* We generate the following code:
     *
     * neg sr0, FOG_COLOUR
     * add sr1, FRAG_COLOUR, sr0
     * saturate sr2, srFACTOR
     * mad oC0, sr1, sr2, FOG_COLOUR
     */
    ssa_temp = program->ssa_count++;
    ssa_temp2 = program->ssa_count++;
    ssa_temp3 = program->ssa_count++;

    vsir_instruction_init_with_params(program, ins, &loc, VSIR_OP_NEG, 1, 1);
    vsir_dst_operand_init_ssa_f32v4(&ins->dst[0], ssa_temp);
    vsir_src_operand_init_parameter_vec4(&ins->src[0], VKD3D_SHADER_PARAMETER_NAME_FOG_COLOUR, VSIR_DATA_F32);
    ins = vsir_program_iterator_next(it);

    vsir_instruction_init_with_params(program, ins, &loc, VSIR_OP_ADD, 1, 2);
    vsir_dst_operand_init_ssa_f32v4(&ins->dst[0], ssa_temp2);
    vsir_src_operand_init_temp_f32v4(&ins->src[0], colour_temp);
    vsir_src_operand_init_ssa_f32v4(&ins->src[1], ssa_temp);
    ins = vsir_program_iterator_next(it);

    vsir_instruction_init_with_params(program, ins, &loc, VSIR_OP_SATURATE, 1, 1);
    vsir_dst_operand_init_ssa_f32(&ins->dst[0], ssa_temp3);
    vsir_src_operand_init_ssa_f32(&ins->src[0], ssa_factor);
    ins = vsir_program_iterator_next(it);

    vsir_instruction_init_with_params(program, ins, &loc, VSIR_OP_MAD, 1, 3);
    vsir_dst_operand_init_output(&ins->dst[0], VSIR_DATA_F32, colour_signature_idx,
            program->output_signature.elements[colour_signature_idx].mask);
    vsir_src_operand_init_ssa_f32v4(&ins->src[0], ssa_temp2);
    vsir_src_operand_init_ssa_f32(&ins->src[1], ssa_temp3);
    vsir_src_operand_init_parameter_vec4(&ins->src[2], VKD3D_SHADER_PARAMETER_NAME_FOG_COLOUR, VSIR_DATA_F32);
    ins = vsir_program_iterator_next(it);

    return VKD3D_OK;
}

static enum vkd3d_result vsir_program_insert_fragment_fog(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct vkd3d_shader_message_context *message_context = ctx->message_context;
    uint32_t colour_signature_idx, fog_signature_idx, colour_temp;
    const struct vkd3d_shader_parameter1 *mode_parameter = NULL;
    const struct vsir_signature_element *fog_element;
    enum vkd3d_shader_fog_fragment_mode mode;
    struct vkd3d_shader_instruction *ins;
    int ret;

    if (program->shader_version.type != VKD3D_SHADER_TYPE_PIXEL)
        return VKD3D_OK;

    if (!vsir_signature_find_sysval(&program->output_signature, VKD3D_SHADER_SV_TARGET, 0, &colour_signature_idx))
        return VKD3D_OK;

    if (!(mode_parameter = vsir_program_get_parameter(program, VKD3D_SHADER_PARAMETER_NAME_FOG_FRAGMENT_MODE)))
        return VKD3D_OK;

    if (mode_parameter->type != VKD3D_SHADER_PARAMETER_TYPE_IMMEDIATE_CONSTANT)
    {
        vkd3d_shader_error(message_context, NULL, VKD3D_SHADER_ERROR_VSIR_NOT_IMPLEMENTED,
                "Unsupported fog fragment mode parameter type %#x.", mode_parameter->type);
        return VKD3D_ERROR_NOT_IMPLEMENTED;
    }
    if (mode_parameter->data_type != VKD3D_SHADER_PARAMETER_DATA_TYPE_UINT32)
    {
        vkd3d_shader_error(message_context, NULL, VKD3D_SHADER_ERROR_VSIR_INVALID_DATA_TYPE,
                "Invalid fog fragment mode parameter data type %#x.", mode_parameter->data_type);
        return VKD3D_ERROR_INVALID_ARGUMENT;
    }
    mode = mode_parameter->u.immediate_constant.u.u32;

    if (mode == VKD3D_SHADER_FOG_FRAGMENT_NONE)
        return VKD3D_OK;

    /* Should have been added by vsir_program_add_fog_input(). */
    if (!(fog_element = vsir_signature_find_element_by_name(&program->input_signature, "FOG", 0)))
    {
        ERR("Fog input not found.\n");
        return VKD3D_ERROR_INVALID_SHADER;
    }
    fog_signature_idx = fog_element - program->input_signature.elements;

    /* We're going to be reading from the output, so we need to go
     * through the whole shader and convert it to a temp. */
    colour_temp = program->temp_count++;

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        if (vsir_instruction_is_dcl(ins))
            continue;

        if (ins->opcode == VSIR_OP_RET)
        {
            if ((ret = insert_fragment_fog_before_ret(program, &it, mode, fog_signature_idx,
                    colour_signature_idx, colour_temp, message_context)) < 0)
                return ret;
            continue;
        }

        for (size_t j = 0; j < ins->dst_count; ++j)
        {
            struct vsir_dst_operand *dst = &ins->dst[j];

            /* Note we run after I/O normalization. */
            if (dst->reg.type == VSIR_REGISTER_OUTPUT && dst->reg.idx[0].offset == colour_signature_idx)
            {
                dst->reg.type = VSIR_REGISTER_TEMP;
                dst->reg.idx[0].offset = colour_temp;
            }
        }
    }

    return VKD3D_OK;
}

static enum vkd3d_result vsir_program_add_fog_output(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    struct vsir_signature *signature = &program->output_signature;
    const struct vkd3d_shader_parameter1 *source_parameter;
    uint32_t register_idx = 0;

    if (!is_pre_rasterization_shader(program->shader_version.type))
        return VKD3D_OK;

    if (!(source_parameter = vsir_program_get_parameter(program, VKD3D_SHADER_PARAMETER_NAME_FOG_SOURCE)))
        return VKD3D_OK;

    if (source_parameter->type == VKD3D_SHADER_PARAMETER_TYPE_IMMEDIATE_CONSTANT)
    {
        enum vkd3d_shader_fog_source source = source_parameter->u.immediate_constant.u.u32;

        if (source == VKD3D_SHADER_FOG_SOURCE_FOG)
            return VKD3D_OK;

        if (source == VKD3D_SHADER_FOG_SOURCE_FOG_OR_SPECULAR_W
                && !vsir_signature_find_element_by_name(signature, "COLOR", 1))
            return VKD3D_OK;
    }

    if (vsir_signature_find_element_by_name(signature, "FOG", 0))
        return VKD3D_OK;

    for (unsigned int i = 0; i < signature->element_count; ++i)
        register_idx = max(register_idx, signature->elements[i].register_index + 1);

    if (!add_signature_element(signature, "FOG", 0, VKD3DSP_WRITEMASK_0, register_idx, VKD3DSIM_LINEAR))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    return VKD3D_OK;
}

static enum vkd3d_result insert_vertex_fog_before_ret(struct vsir_program *program, struct vsir_program_iterator *it,
        enum vkd3d_shader_fog_source source, uint32_t temp, uint32_t fog_signature_idx, uint32_t source_signature_idx)
{
    const struct vsir_signature_element *e = &program->output_signature.elements[source_signature_idx];
    struct vkd3d_shader_instruction *ret = vsir_program_iterator_current(it);
    const struct vkd3d_shader_location loc = ret->location;
    struct vkd3d_shader_instruction *ins;

    if (!(ins = vsir_program_iterator_insert_before_and_move(it, 2)))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    /* Write the fog output. */
    vsir_instruction_init_with_params(program, ins, &loc, VSIR_OP_MOV, 1, 1);
    vsir_dst_operand_init_output(&ins->dst[0], VSIR_DATA_F32, fog_signature_idx, 0x1);
    vsir_src_operand_init_temp_f32v4(&ins->src[0], temp);
    if (source == VKD3D_SHADER_FOG_SOURCE_Z)
        ins->src[0].swizzle = VKD3D_SHADER_SWIZZLE(Z, Z, Z, Z);
    else /* Position or specular W. */
        ins->src[0].swizzle = VKD3D_SHADER_SWIZZLE(W, W, W, W);
    ins = vsir_program_iterator_next(it);

    /* Write the position or specular output. */
    vsir_instruction_init_with_params(program, ins, &loc, VSIR_OP_MOV, 1, 1);
    vsir_dst_operand_init_output(&ins->dst[0],
            vsir_data_type_from_component_type(e->component_type), source_signature_idx, e->mask);
    vsir_src_operand_init_temp_f32v4(&ins->src[0], temp);
    ins = vsir_program_iterator_next(it);

    return VKD3D_OK;
}

static enum vkd3d_result vsir_program_insert_vertex_fog(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct vkd3d_shader_message_context *message_context = ctx->message_context;
    const struct vkd3d_shader_parameter1 *source_parameter = NULL;
    uint32_t fog_signature_idx, source_signature_idx, temp;
    const struct vsir_signature_element *e;
    struct vkd3d_shader_instruction *ins;
    enum vkd3d_shader_fog_source source;

    if (!is_pre_rasterization_shader(program->shader_version.type))
        return VKD3D_OK;

    if (!(source_parameter = vsir_program_get_parameter(program, VKD3D_SHADER_PARAMETER_NAME_FOG_SOURCE)))
        return VKD3D_OK;

    if (source_parameter->type != VKD3D_SHADER_PARAMETER_TYPE_IMMEDIATE_CONSTANT)
    {
        vkd3d_shader_error(message_context, NULL, VKD3D_SHADER_ERROR_VSIR_NOT_IMPLEMENTED,
                "Unsupported fog source parameter type %#x.", source_parameter->type);
        return VKD3D_ERROR_NOT_IMPLEMENTED;
    }
    if (source_parameter->data_type != VKD3D_SHADER_PARAMETER_DATA_TYPE_UINT32)
    {
        vkd3d_shader_error(message_context, NULL, VKD3D_SHADER_ERROR_VSIR_INVALID_DATA_TYPE,
                "Invalid fog source parameter data type %#x.", source_parameter->data_type);
        return VKD3D_ERROR_INVALID_ARGUMENT;
    }
    source = source_parameter->u.immediate_constant.u.u32;

    TRACE("Fog source %#x.\n", source);

    if (source == VKD3D_SHADER_FOG_SOURCE_FOG)
        return VKD3D_OK;

    if (source == VKD3D_SHADER_FOG_SOURCE_FOG_OR_SPECULAR_W)
    {
        if (program->has_fog || !(e = vsir_signature_find_element_by_name(&program->output_signature, "COLOR", 1)))
            return VKD3D_OK;
        source_signature_idx = e - program->output_signature.elements;
    }
    else
    {
        if (!vsir_signature_find_sysval(&program->output_signature,
                VKD3D_SHADER_SV_POSITION, 0, &source_signature_idx))
        {
            vkd3d_shader_error(ctx->message_context, &ctx->null_location,
                    VKD3D_SHADER_ERROR_VSIR_MISSING_SEMANTIC, "Shader does not write position.");
            return VKD3D_ERROR_INVALID_SHADER;
        }
    }

    if (!(e = vsir_signature_find_element_by_name(&program->output_signature, "FOG", 0)))
    {
        ERR("Fog output not found.\n");
        return VKD3D_ERROR_INVALID_SHADER;
    }
    fog_signature_idx = e - program->output_signature.elements;

    temp = program->temp_count++;

    /* Insert a fog write before each ret, and convert either specular or
     * position output to a temp. */
    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        if (vsir_instruction_is_dcl(ins))
            continue;

        if (ins->opcode == VSIR_OP_RET)
        {
            int ret;

            if ((ret = insert_vertex_fog_before_ret(program, &it, source, temp,
                    fog_signature_idx, source_signature_idx)) < 0)
                return ret;
            continue;
        }

        for (size_t j = 0; j < ins->dst_count; ++j)
        {
            struct vsir_dst_operand *dst = &ins->dst[j];

            /* Note we run after I/O normalization. */
            if (dst->reg.type == VSIR_REGISTER_OUTPUT && dst->reg.idx[0].offset == source_signature_idx)
            {
                dst->reg.type = VSIR_REGISTER_TEMP;
                dst->reg.idx[0].offset = temp;
            }
        }
    }

    program->has_fog = true;

    return VKD3D_OK;
}


/* Distinguishes between instruction sources which are masked, where the used
 * components of the source are determined by the write mask, and sources which
 * are not masked, where the used components are pre-defined.
 *
 * E.g. "add r0.yz, r1.xyzw, r2.xyzw" uses the .yz components of r1 and r2, and
 * therefore those sources are considered "masked", but
 * "dp3 r0.y, r1.xyzw, r2.xyzw" uses the .xyz components. */
static bool vsir_src_is_masked(enum vkd3d_shader_opcode opcode, unsigned int src_idx)
{
    switch (opcode)
    {
        case VSIR_OP_ABS:
        case VSIR_OP_ACOS:
        case VSIR_OP_ADD:
        case VSIR_OP_AND:
        case VSIR_OP_ASIN:
        case VSIR_OP_ATAN:
        case VSIR_OP_BFI:
        case VSIR_OP_BFREV:
        case VSIR_OP_CMP:
        case VSIR_OP_CND:
        case VSIR_OP_COS:
        case VSIR_OP_COUNTBITS:
        case VSIR_OP_DADD: /* NB: These are masked, but the mask is double-sized. */
        case VSIR_OP_DDIV:
        case VSIR_OP_DFMA:
        case VSIR_OP_DIV:
        case VSIR_OP_DMAX:
        case VSIR_OP_DMIN:
        case VSIR_OP_DMOV:
        case VSIR_OP_DMOVC:
        case VSIR_OP_DMUL:
        case VSIR_OP_DRCP:
        case VSIR_OP_DSX:
        case VSIR_OP_DSX_COARSE:
        case VSIR_OP_DSX_FINE:
        case VSIR_OP_DSY:
        case VSIR_OP_DSY_COARSE:
        case VSIR_OP_DSY_FINE:
        case VSIR_OP_EQO:
        case VSIR_OP_EQU:
        case VSIR_OP_EXP:
        case VSIR_OP_EXPP:
        case VSIR_OP_F16TOF32:
        case VSIR_OP_F32TOF16:
        case VSIR_OP_FIRSTBIT_HI:
        case VSIR_OP_FIRSTBIT_LO:
        case VSIR_OP_FIRSTBIT_SHI:
        case VSIR_OP_FRC:
        case VSIR_OP_FREM:
        case VSIR_OP_FTOD:
        case VSIR_OP_FTOI:
        case VSIR_OP_FTOU:
        case VSIR_OP_GEO:
        case VSIR_OP_GEU:
        case VSIR_OP_HCOS:
        case VSIR_OP_HSIN:
        case VSIR_OP_HTAN:
        case VSIR_OP_IADD:
        case VSIR_OP_IBFE:
        case VSIR_OP_IDIV:
        case VSIR_OP_IEQ:
        case VSIR_OP_IGE:
        case VSIR_OP_ILOG2:
        case VSIR_OP_ILT:
        case VSIR_OP_IMAD:
        case VSIR_OP_IMAX:
        case VSIR_OP_IMIN:
        case VSIR_OP_IMUL:
        case VSIR_OP_IMUL_LOW:
        case VSIR_OP_INE:
        case VSIR_OP_INEG:
        case VSIR_OP_IREM:
        case VSIR_OP_ISFINITE:
        case VSIR_OP_ISHL:
        case VSIR_OP_ISHR:
        case VSIR_OP_ISINF:
        case VSIR_OP_ISNAN:
        case VSIR_OP_ITOD:
        case VSIR_OP_ITOF:
        case VSIR_OP_ITOI:
        case VSIR_OP_LOG:
        case VSIR_OP_LOGP:
        case VSIR_OP_LRP:
        case VSIR_OP_LTO:
        case VSIR_OP_LTU:
        case VSIR_OP_MAD:
        case VSIR_OP_MAX:
        case VSIR_OP_MIN:
        case VSIR_OP_MOV:
        case VSIR_OP_MOVA:
        case VSIR_OP_MOVC:
        case VSIR_OP_MSAD: /* FIXME: Is this correct? */
        case VSIR_OP_MUL:
        case VSIR_OP_NEG:
        case VSIR_OP_NEO:
        case VSIR_OP_NEU:
        case VSIR_OP_NOT:
        case VSIR_OP_OR:
        case VSIR_OP_ORD:
        case VSIR_OP_PHI:
        case VSIR_OP_POW:
        case VSIR_OP_QUAD_READ_ACROSS_D:
        case VSIR_OP_QUAD_READ_ACROSS_X:
        case VSIR_OP_QUAD_READ_ACROSS_Y:
        case VSIR_OP_RCP:
        case VSIR_OP_ROUND_NE:
        case VSIR_OP_ROUND_NI:
        case VSIR_OP_ROUND_PI:
        case VSIR_OP_ROUND_Z:
        case VSIR_OP_RSQ:
        case VSIR_OP_SATURATE:
        case VSIR_OP_SETP:
        case VSIR_OP_SGE:
        case VSIR_OP_SGN:
        case VSIR_OP_SIN:
        case VSIR_OP_SINCOS: /* FIXME: Only for sm4. */
        case VSIR_OP_SLT:
        case VSIR_OP_SQRT:
        case VSIR_OP_SUB:
        case VSIR_OP_SWAPC:
        case VSIR_OP_TAN:
        case VSIR_OP_UBFE:
        case VSIR_OP_UDIV:
        case VSIR_OP_UDIV_SIMPLE:
        case VSIR_OP_UGE:
        case VSIR_OP_ULOG2:
        case VSIR_OP_ULT:
        case VSIR_OP_UMAX:
        case VSIR_OP_UMIN:
        case VSIR_OP_UMUL:
        case VSIR_OP_UNO:
        case VSIR_OP_UREM:
        case VSIR_OP_USHR:
        case VSIR_OP_UTOD:
        case VSIR_OP_UTOF:
        case VSIR_OP_UTOU:
        case VSIR_OP_WAVE_ACTIVE_ALL_EQUAL:
        case VSIR_OP_WAVE_ACTIVE_BIT_AND:
        case VSIR_OP_WAVE_ACTIVE_BIT_OR:
        case VSIR_OP_WAVE_ACTIVE_BIT_XOR:
        case VSIR_OP_WAVE_ALL_TRUE:
        case VSIR_OP_WAVE_ANY_TRUE:
        case VSIR_OP_WAVE_OP_ADD:
        case VSIR_OP_WAVE_OP_IMAX:
        case VSIR_OP_WAVE_OP_IMIN:
        case VSIR_OP_WAVE_OP_MAX:
        case VSIR_OP_WAVE_OP_MIN:
        case VSIR_OP_WAVE_OP_MUL:
        case VSIR_OP_WAVE_OP_UMAX:
        case VSIR_OP_WAVE_OP_UMIN:
        case VSIR_OP_WAVE_READ_LANE_FIRST:
        case VSIR_OP_XOR:
            return true;

        /* Atomics can't have a writemask. */
        case VSIR_OP_ATOMIC_AND:
        case VSIR_OP_ATOMIC_CMP_STORE:
        case VSIR_OP_ATOMIC_IADD:
        case VSIR_OP_ATOMIC_IMAX:
        case VSIR_OP_ATOMIC_IMIN:
        case VSIR_OP_ATOMIC_OR:
        case VSIR_OP_ATOMIC_UMAX:
        case VSIR_OP_ATOMIC_UMIN:
        case VSIR_OP_ATOMIC_XOR:
        case VSIR_OP_BEM:
        case VSIR_OP_BRANCH:
        case VSIR_OP_BREAK:
        case VSIR_OP_BREAKC:
        case VSIR_OP_BREAKP:
        case VSIR_OP_BUFINFO:
        case VSIR_OP_CALL:
        case VSIR_OP_CALLNZ:
        case VSIR_OP_CASE:
        case VSIR_OP_CHECK_ACCESS_FULLY_MAPPED: /* FIXME: Is this correct? */
        case VSIR_OP_CONTINUE:
        case VSIR_OP_CONTINUEP:
        case VSIR_OP_CRS:
        case VSIR_OP_CUT:
        case VSIR_OP_CUT_STREAM:
        case VSIR_OP_DCL:
        case VSIR_OP_DCL_CONSTANT_BUFFER:
        case VSIR_OP_DCL_FUNCTION_BODY:
        case VSIR_OP_DCL_FUNCTION_TABLE:
        case VSIR_OP_DCL_GLOBAL_FLAGS:
        case VSIR_OP_DCL_GS_INSTANCES:
        case VSIR_OP_DCL_HS_FORK_PHASE_INSTANCE_COUNT:
        case VSIR_OP_DCL_HS_JOIN_PHASE_INSTANCE_COUNT:
        case VSIR_OP_DCL_HS_MAX_TESSFACTOR:
        case VSIR_OP_DCL_IMMEDIATE_CONSTANT_BUFFER:
        case VSIR_OP_DCL_INDEXABLE_TEMP:
        case VSIR_OP_DCL_INDEX_RANGE:
        case VSIR_OP_DCL_INPUT:
        case VSIR_OP_DCL_INPUT_CONTROL_POINT_COUNT:
        case VSIR_OP_DCL_INPUT_PRIMITIVE:
        case VSIR_OP_DCL_INPUT_PS:
        case VSIR_OP_DCL_INPUT_PS_SGV:
        case VSIR_OP_DCL_INPUT_PS_SIV:
        case VSIR_OP_DCL_INPUT_SGV:
        case VSIR_OP_DCL_INPUT_SIV:
        case VSIR_OP_DCL_INTERFACE:
        case VSIR_OP_DCL_OUTPUT:
        case VSIR_OP_DCL_OUTPUT_CONTROL_POINT_COUNT:
        case VSIR_OP_DCL_OUTPUT_SGV:
        case VSIR_OP_DCL_OUTPUT_SIV:
        case VSIR_OP_DCL_OUTPUT_TOPOLOGY:
        case VSIR_OP_DCL_RESOURCE_RAW:
        case VSIR_OP_DCL_RESOURCE_STRUCTURED:
        case VSIR_OP_DCL_SAMPLER:
        case VSIR_OP_DCL_STREAM:
        case VSIR_OP_DCL_TEMPS:
        case VSIR_OP_DCL_TESSELLATOR_DOMAIN:
        case VSIR_OP_DCL_TESSELLATOR_OUTPUT_PRIMITIVE:
        case VSIR_OP_DCL_TESSELLATOR_PARTITIONING:
        case VSIR_OP_DCL_TGSM_RAW:
        case VSIR_OP_DCL_TGSM_STRUCTURED:
        case VSIR_OP_DCL_THREAD_GROUP:
        case VSIR_OP_DCL_UAV_RAW:
        case VSIR_OP_DCL_UAV_STRUCTURED:
        case VSIR_OP_DCL_UAV_TYPED:
        case VSIR_OP_DCL_VERTICES_OUT:
        case VSIR_OP_DEF:
        case VSIR_OP_DEFAULT:
        case VSIR_OP_DEFB:
        case VSIR_OP_DEFI:
        case VSIR_OP_DEQO:
        case VSIR_OP_DGEO:
        case VSIR_OP_DISCARD:
        case VSIR_OP_DLT:
        case VSIR_OP_DNE:
        case VSIR_OP_DP2:
        case VSIR_OP_DP2ADD:
        case VSIR_OP_DP3:
        case VSIR_OP_DP4:
        case VSIR_OP_DST:
        case VSIR_OP_DTOF:
        case VSIR_OP_DTOI:
        case VSIR_OP_DTOU:
        case VSIR_OP_ELSE:
        case VSIR_OP_EMIT:
        case VSIR_OP_EMIT_STREAM:
        case VSIR_OP_ENDIF:
        case VSIR_OP_ENDLOOP:
        case VSIR_OP_ENDREP:
        case VSIR_OP_ENDSWITCH:
        case VSIR_OP_FCALL:
        case VSIR_OP_HS_CONTROL_POINT_PHASE:
        case VSIR_OP_HS_DECLS:
        case VSIR_OP_HS_FORK_PHASE:
        case VSIR_OP_HS_JOIN_PHASE:
        case VSIR_OP_IF:
        case VSIR_OP_IFC:
        /* It's unclear if any mapping is done for the source value.
         * Does it require replicate swizzle? */
        case VSIR_OP_IMM_ATOMIC_ALLOC:
        case VSIR_OP_IMM_ATOMIC_AND:
        case VSIR_OP_IMM_ATOMIC_CMP_EXCH:
        case VSIR_OP_IMM_ATOMIC_CONSUME:
        case VSIR_OP_IMM_ATOMIC_EXCH:
        case VSIR_OP_IMM_ATOMIC_IADD:
        case VSIR_OP_IMM_ATOMIC_IMAX:
        case VSIR_OP_IMM_ATOMIC_IMIN:
        case VSIR_OP_IMM_ATOMIC_OR:
        case VSIR_OP_IMM_ATOMIC_UMAX:
        case VSIR_OP_IMM_ATOMIC_UMIN:
        case VSIR_OP_IMM_ATOMIC_XOR:
        case VSIR_OP_LABEL:
        case VSIR_OP_LOOP:
        case VSIR_OP_LIT:
        case VSIR_OP_M3x2:
        case VSIR_OP_M3x3:
        case VSIR_OP_M3x4:
        case VSIR_OP_M4x3:
        case VSIR_OP_M4x4:
        case VSIR_OP_NOP:
        /* NRM writemask must be .xyz or .xyzw. */
        case VSIR_OP_NRM:
        case VSIR_OP_PHASE:
        case VSIR_OP_REP:
        case VSIR_OP_RET:
        case VSIR_OP_RETP:
        /* Store instructions always require a trivial writemask. */
        case VSIR_OP_STORE_RAW:
        case VSIR_OP_STORE_STRUCTURED:
        case VSIR_OP_STORE_UAV_TYPED:
        case VSIR_OP_SWITCH:
        case VSIR_OP_SWITCH_MONOLITHIC:
        case VSIR_OP_SYNC:
        case VSIR_OP_TEX:
        case VSIR_OP_TEXBEM:
        case VSIR_OP_TEXBEML:
        case VSIR_OP_TEXCOORD:
        case VSIR_OP_TEXCRD:
        case VSIR_OP_TEXDEPTH:
        case VSIR_OP_TEXDP3:
        case VSIR_OP_TEXDP3TEX:
        case VSIR_OP_TEXKILL:
        case VSIR_OP_TEXLD:
        case VSIR_OP_TEXLDD:
        case VSIR_OP_TEXLDL:
        case VSIR_OP_TEXM3x2DEPTH:
        case VSIR_OP_TEXM3x2PAD:
        case VSIR_OP_TEXM3x2TEX:
        case VSIR_OP_TEXM3x3:
        case VSIR_OP_TEXM3x3DIFF:
        case VSIR_OP_TEXM3x3PAD:
        case VSIR_OP_TEXM3x3SPEC:
        case VSIR_OP_TEXM3x3TEX:
        case VSIR_OP_TEXM3x3VSPEC:
        case VSIR_OP_TEXREG2AR:
        case VSIR_OP_TEXREG2GB:
        case VSIR_OP_TEXREG2RGB:
        case VSIR_OP_WAVE_ACTIVE_BALLOT:
        case VSIR_OP_WAVE_ALL_BIT_COUNT:
        case VSIR_OP_WAVE_IS_FIRST_LANE:
        case VSIR_OP_WAVE_PREFIX_BIT_COUNT:
            return false;

        case VSIR_OP_QUAD_READ_LANE_AT:
        case VSIR_OP_WAVE_READ_LANE_AT:
            return (src_idx == 0);

        /* sm4 resource instructions are an odd case, since they're not actually
         * per-component. However, the "swizzle" placed on the resource allows
         * arbitrary destination writemasks to be used.
         *
         * This means that for the purposes of the "remapping" done by
         * temp_allocator_set_dst(), we can basically treat those sources as
         * "mapped", altering them when we reassign the destination writemask. */

        /* FIXME: The documentation seems to say that these instructions behave
         * this way, but is it correct?
         * (It's silent about EVAL_*, but presumably they behave the same way.) */
        case VSIR_OP_EVAL_CENTROID:
        case VSIR_OP_EVAL_SAMPLE_INDEX:
        case VSIR_OP_EVAL_SNAPPED: /* WINESKIN */
        case VSIR_OP_SAMPLE_INFO:
        case VSIR_OP_SAMPLE_POS:
            return (src_idx == 0);
        case VSIR_OP_GATHER4:
        case VSIR_OP_GATHER4_C:
        case VSIR_OP_GATHER4_C_S:
        case VSIR_OP_GATHER4_S:
        case VSIR_OP_LD:
        case VSIR_OP_LD2DMS:
        case VSIR_OP_LD2DMS_S:
        case VSIR_OP_LD_RAW:
        case VSIR_OP_LD_RAW_S:
        case VSIR_OP_LD_S:
        case VSIR_OP_LD_UAV_TYPED:
        case VSIR_OP_LD_UAV_TYPED_S:
        case VSIR_OP_LOD:
        case VSIR_OP_RESINFO:
        case VSIR_OP_SAMPLE:
        case VSIR_OP_SAMPLE_B:
        case VSIR_OP_SAMPLE_B_CL_S:
        case VSIR_OP_SAMPLE_C:
        case VSIR_OP_SAMPLE_CL_S:
        case VSIR_OP_SAMPLE_C_CL_S:
        case VSIR_OP_SAMPLE_C_LZ:
        case VSIR_OP_SAMPLE_C_LZ_S:
        case VSIR_OP_SAMPLE_GRAD:
        case VSIR_OP_SAMPLE_GRAD_CL_S:
        case VSIR_OP_SAMPLE_LOD:
        case VSIR_OP_SAMPLE_LOD_S:
            return (src_idx == 1);
        case VSIR_OP_GATHER4_PO:
        case VSIR_OP_GATHER4_PO_C:
        case VSIR_OP_GATHER4_PO_C_S:
        case VSIR_OP_GATHER4_PO_S:
        case VSIR_OP_LD_STRUCTURED:
        case VSIR_OP_LD_STRUCTURED_S:
            return (src_idx == 2);

        case VSIR_OP_INVALID:
        case VSIR_OP_COUNT:
            break;
    }

    vkd3d_unreachable();
}

/* WINESKIN: the kinds of value a register holds, see temp_allocator_open_register(). */
#define TEMP_CLASS_FLOAT 0x1
#define TEMP_CLASS_INTEGER 0x2

struct liveness_tracker
{
    struct liveness_tracker_reg
    {
        bool written;
        bool fixed_mask;
        uint8_t mask;
        uint8_t classes; /* WINESKIN: TEMP_CLASS_* of its accesses */
        bool local; /* WINESKIN: see track_local_temps() */
        unsigned int interior_loop_start, interior_loop_depth;
        unsigned int first_write, last_access, last_read;
    } *ssa_regs, *temp_regs;
};

/* WINESKIN */
static uint8_t temp_class_from_data_type(enum vsir_data_type data_type)
{
    if (data_type_is_integer(data_type) || data_type_is_bool(data_type))
        return TEMP_CLASS_INTEGER;
    if (data_type_is_floating_point(data_type) || data_type == VSIR_DATA_SNORM || data_type == VSIR_DATA_UNORM)
        return TEMP_CLASS_FLOAT;
    return 0;
}

static void liveness_track_src(struct liveness_tracker *tracker, struct vsir_src_operand *src, unsigned int index)
{
    struct liveness_tracker_reg *reg;

    for (unsigned int k = 0; k < src->reg.idx_count; ++k)
    {
        if (src->reg.idx[k].rel_addr)
            liveness_track_src(tracker, src->reg.idx[k].rel_addr, index);
    }

    if (src->reg.type == VSIR_REGISTER_SSA)
        reg = &tracker->ssa_regs[src->reg.idx[0].offset];
    else if (src->reg.type == VSIR_REGISTER_TEMP)
        reg = &tracker->temp_regs[src->reg.idx[0].offset];
    else
        return;

    reg->last_read = index;
    reg->last_access = index;
    reg->classes |= temp_class_from_data_type(src->reg.data_type);
    if (!reg->written)
    {
        WARN("Register %s%u used uninitialised in instruction %u. Recording implicit write.\n",
                vsir_register_type_get_name(src->reg.type, NULL), src->reg.idx[0].offset, index);
        reg->first_write = index;
        reg->last_access = index;
        reg->written = true;
    }
}

static void liveness_track_dst(struct liveness_tracker *tracker, struct vsir_dst_operand *dst,
        unsigned int index, const struct vkd3d_shader_version *version, enum vkd3d_shader_opcode opcode)
{
    struct liveness_tracker_reg *reg;

    for (unsigned int k = 0; k < dst->reg.idx_count; ++k)
    {
        if (dst->reg.idx[k].rel_addr)
            liveness_track_src(tracker, dst->reg.idx[k].rel_addr, index);
    }

    if (dst->reg.type == VSIR_REGISTER_SSA)
        reg = &tracker->ssa_regs[dst->reg.idx[0].offset];
    else if (dst->reg.type == VSIR_REGISTER_TEMP)
        reg = &tracker->temp_regs[dst->reg.idx[0].offset];
    else
        return;

    if (!reg->written)
        reg->first_write = index;
    reg->last_access = index;
    reg->written = true;
    reg->mask |= dst->write_mask;
    reg->classes |= temp_class_from_data_type(dst->reg.data_type);

    switch (opcode)
    {
        case VSIR_OP_BEM:
        case VSIR_OP_CRS:
        case VSIR_OP_DST:
        case VSIR_OP_LIT:
        case VSIR_OP_M3x2:
        case VSIR_OP_M3x3:
        case VSIR_OP_M3x4:
        case VSIR_OP_M4x3:
        case VSIR_OP_M4x4:
        case VSIR_OP_NRM:
        case VSIR_OP_TEX:
        case VSIR_OP_TEXBEM:
        case VSIR_OP_TEXBEML:
        case VSIR_OP_TEXCOORD:
        case VSIR_OP_TEXCRD:
        case VSIR_OP_TEXDEPTH:
        case VSIR_OP_TEXDP3:
        case VSIR_OP_TEXDP3TEX:
        case VSIR_OP_TEXLD:
        case VSIR_OP_TEXLDD:
        case VSIR_OP_TEXLDL:
        case VSIR_OP_TEXM3x2DEPTH:
        case VSIR_OP_TEXM3x2PAD:
        case VSIR_OP_TEXM3x2TEX:
        case VSIR_OP_TEXM3x3:
        case VSIR_OP_TEXM3x3DIFF:
        case VSIR_OP_TEXM3x3PAD:
        case VSIR_OP_TEXM3x3SPEC:
        case VSIR_OP_TEXM3x3TEX:
        case VSIR_OP_TEXM3x3VSPEC:
        case VSIR_OP_TEXREG2AR:
        case VSIR_OP_TEXREG2GB:
        case VSIR_OP_TEXREG2RGB:
            /* All of these instructions have fixed destinations—they can
             * in some cases be masked, but the destination cannot be
             * reallocated to a different set of components. */
        case VSIR_OP_IMUL:
        case VSIR_OP_SWAPC:
        case VSIR_OP_UDIV:
        case VSIR_OP_UMUL:
            /* These instructions don't have fixed destinations, but they have
             * multiple destination and are per-component, meaning that the
             * destination masks for each component have to match.
             * This is a bit tricky to pull off, so for now we just force
             * these to have a fixed mask as well.
             * This assumes that the destination masks are equal to each other
             * to begin with! */
            reg->fixed_mask = true;
            break;

        case VSIR_OP_SINCOS:
            /* sm1 has a fixed destination like LIT, NRM.
             * sm4 is two-component and masked, like IMUL. */
            if (version->major < 3)
            {
                /* We have the additional constraint here that sincos scratches
                 * whichever components of .xyz it doesn't write. We can achieve
                 * this by simply adding those components to reg->mask. */
                reg->mask |= 0x7;
            }
            reg->fixed_mask = true;
            break;

        default:
            break;
    }
}

static void liveness_tracker_cleanup(struct liveness_tracker *tracker)
{
    vkd3d_free(tracker->ssa_regs);
}

/* WINESKIN: whether an instruction begins or ends a stretch of instructions that are executed one after the other. */
static bool vsir_opcode_is_control_flow(enum vkd3d_shader_opcode opcode)
{
    switch (opcode)
    {
        case VSIR_OP_CASE:
        case VSIR_OP_DEFAULT:
        case VSIR_OP_ELSE:
        case VSIR_OP_ENDIF:
        case VSIR_OP_ENDLOOP:
        case VSIR_OP_ENDREP:
        case VSIR_OP_ENDSWITCH:
        case VSIR_OP_HS_CONTROL_POINT_PHASE:
        case VSIR_OP_HS_FORK_PHASE:
        case VSIR_OP_HS_JOIN_PHASE:
        case VSIR_OP_IF:
        case VSIR_OP_IFC:
        case VSIR_OP_LABEL:
        case VSIR_OP_LOOP:
        case VSIR_OP_REP:
        case VSIR_OP_SWITCH:
            return true;

        default:
            return false;
    }
}

/* WINESKIN */
struct local_temp
{
    unsigned int stretch;
    uint8_t written, read_before_write;
    bool seen, shared;
};

static void local_temps_track_read(struct local_temp *temps, const struct vsir_src_operand *src, unsigned int stretch)
{
    struct local_temp *temp;

    for (unsigned int i = 0; i < src->reg.idx_count; ++i)
    {
        if (src->reg.idx[i].rel_addr)
            local_temps_track_read(temps, src->reg.idx[i].rel_addr, stretch);
    }

    if (src->reg.type != VSIR_REGISTER_TEMP)
        return;

    temp = &temps[src->reg.idx[0].offset];
    if (!temp->seen || temp->stretch != stretch)
        temp->shared = true;
    for (unsigned int i = 0; i < VKD3D_VEC4_SIZE; ++i)
        temp->read_before_write |= (1u << vsir_swizzle_get_component(src->swizzle, i)) & ~temp->written;
}

/* WINESKIN: A temporary is local when all its uses are in one stretch of instructions without control flow, and it has
 * no component that is read there before it is written. Such a temporary carries nothing from one iteration of a loop
 * to the next. */
static enum vkd3d_result track_local_temps(struct vsir_program *program, struct liveness_tracker *tracker)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct vkd3d_shader_instruction *ins;
    unsigned int stretch = 0, i, j;
    struct local_temp *temps;

    if (!program->temp_count)
        return VKD3D_OK;
    if (!(temps = vkd3d_calloc(program->temp_count, sizeof(*temps))))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        for (i = 0; i < ins->src_count; ++i)
            local_temps_track_read(temps, &ins->src[i], stretch);

        for (i = 0; i < ins->dst_count; ++i)
        {
            const struct vsir_operand *reg = &ins->dst[i].reg;
            struct local_temp *temp;

            for (j = 0; j < reg->idx_count; ++j)
            {
                if (reg->idx[j].rel_addr)
                    local_temps_track_read(temps, reg->idx[j].rel_addr, stretch);
            }
            if (reg->type != VSIR_REGISTER_TEMP)
                continue;

            temp = &temps[reg->idx[0].offset];
            if (!temp->seen)
                temp->stretch = stretch;
            else if (temp->stretch != stretch)
                temp->shared = true;
            temp->seen = true;
            temp->written |= ins->dst[i].write_mask;
        }

        if (vsir_opcode_is_control_flow(ins->opcode))
            ++stretch;
    }

    /* A component that nothing writes has no value to keep. */
    for (i = 0; i < program->temp_count; ++i)
        tracker->temp_regs[i].local = temps[i].seen && !temps[i].shared
                && !(temps[i].read_before_write & temps[i].written);

    vkd3d_free(temps);
    return VKD3D_OK;
}

static enum vkd3d_result track_liveness(struct vsir_program *program,
        struct liveness_tracker *tracker, bool local_temps)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct vkd3d_shader_instruction *ins;
    struct liveness_tracker_reg *regs;
    unsigned int loop_depth = 0;
    unsigned int loop_start = 0;
    unsigned int i;

    memset(tracker, 0, sizeof(*tracker));

    if (!(regs = vkd3d_calloc(program->ssa_count + program->temp_count, sizeof(*regs))))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    tracker->ssa_regs = regs;
    tracker->temp_regs = &regs[program->ssa_count];
    /* WINESKIN */
    if (local_temps && track_local_temps(program, tracker) < 0)
    {
        vkd3d_free(regs);
        tracker->ssa_regs = tracker->temp_regs = NULL;
        return VKD3D_ERROR_OUT_OF_MEMORY;
    }

    for (ins = vsir_program_iterator_head(&it), i = 0; ins; ins = vsir_program_iterator_next(&it), ++i)
    {
        if (ins->opcode == VSIR_OP_LOOP || ins->opcode == VSIR_OP_REP)
        {
            if (!loop_depth++)
                loop_start = i;

            for (unsigned int j = 0; j < program->ssa_count; ++j)
            {
                struct liveness_tracker_reg *reg = &tracker->ssa_regs[j];

                /* Only track the topmost loop started after this SSA was
                 * written. We need to extend the liveness to its end
                 * if it is in fact read at any point during that loop. */
                if (reg->written && !reg->interior_loop_depth)
                {
                    reg->interior_loop_start = i;
                    reg->interior_loop_depth = loop_depth;
                }
            }
        }
        else if (ins->opcode == VSIR_OP_ENDLOOP || ins->opcode == VSIR_OP_ENDREP)
        {
            --loop_depth;

            /* SSA registers should always be written before they are read.
             * Moreover, if they are written in a loop, all reads must be
             * inside the same loop. However, reads can be inside a loop
             * that follows the write.
             *
             * In this case, the register must not be scratched between
             * iterations of the loop, so we need to extend the liveness
             * to the end of the loop. We track the beginning of each
             * immediate child loop that follows the write, and if the last
             * access was after that loop began, extend it to the loop end.
             *
             * For temps, we don't have these restrictions. A temp can be
             * written at the end of the loop and read earlier in the same
             * loop, and the value has to be preserved, so we need to extend
             * both the first write and last access. It may be possible to
             * be more sophisticated, but many of the cases that matter are
             * affected by other optimizations such as copy propagation
             * anyway.
             */
            for (unsigned int j = 0; j < program->ssa_count; ++j)
            {
                struct liveness_tracker_reg *reg = &tracker->ssa_regs[j];

                if (reg->written && reg->interior_loop_depth == loop_depth + 1)
                {
                    if (reg->last_access > reg->interior_loop_start)
                        reg->last_access = i;
                    if (reg->last_read > reg->interior_loop_start)
                        reg->last_read = i;

                    reg->interior_loop_depth = 0;
                }
            }

            if (!loop_depth)
            {
                for (unsigned int j = 0; j < program->temp_count; ++j)
                {
                    struct liveness_tracker_reg *reg = &tracker->temp_regs[j];

                    if (reg->local) /* WINESKIN */
                        continue;
                    if (reg->first_write > loop_start)
                        reg->first_write = loop_start;
                    if (reg->last_access > loop_start && reg->last_access < i)
                        reg->last_access = i;
                    if (reg->last_read > loop_start && reg->last_read < i)
                        reg->last_read = i;
                }
            }
        }

        for (unsigned int j = 0; j < ins->dst_count; ++j)
            liveness_track_dst(tracker, &ins->dst[j], i, &program->shader_version, ins->opcode);
        for (unsigned int j = 0; j < ins->src_count; ++j)
            liveness_track_src(tracker, &ins->src[j], i);
    }

    return VKD3D_OK;
}

struct temp_allocator
{
    struct vkd3d_shader_message_context *message_context;
    struct temp_allocator_reg
    {
        struct liveness_tracker_reg *liveness_reg;
        uint8_t allocated_mask;
        uint32_t temp_id;
        enum vsir_register_type type;
        unsigned int idx;
        bool force_first;
        bool fixed_mask;
    } *ssa_regs, *temp_regs;
    size_t ssa_count, temp_count;
    unsigned int new_temp_count;
    enum vkd3d_result result;
    uint8_t *current_allocation;
    /* WINESKIN: the TEMP_CLASS_* each register holds, when values are kept apart by kind */
    uint8_t *register_class;
    bool separate_classes; /* WINESKIN */
    bool ps_1_x;
};

static void temp_allocator_set_src(struct temp_allocator *allocator, struct vsir_src_operand *src)
{
    struct temp_allocator_reg *reg;

    for (unsigned int k = 0; k < src->reg.idx_count; ++k)
    {
        if (src->reg.idx[k].rel_addr)
            temp_allocator_set_src(allocator, src->reg.idx[k].rel_addr);
    }

    if (src->reg.type == VSIR_REGISTER_SSA)
        reg = &allocator->ssa_regs[src->reg.idx[0].offset];
    else if (src->reg.type == VSIR_REGISTER_TEMP)
        reg = &allocator->temp_regs[src->reg.idx[0].offset];
    else
        return;

    src->reg.type = VSIR_REGISTER_TEMP;
    src->reg.dimension = VSIR_DIMENSION_VEC4;
    src->reg.idx[0].offset = reg->temp_id;

    if (reg->fixed_mask)
        return;
    src->swizzle = vsir_combine_swizzles(vsir_swizzle_from_writemask(reg->allocated_mask), src->swizzle);
}

static uint32_t vsir_map_swizzle(uint32_t swizzle, unsigned int writemask)
{
    unsigned int src_component = 0;
    uint32_t ret = 0;

    /* Leave replicate swizzles alone; some instructions need them. */
    if (swizzle == VKD3D_SHADER_SWIZZLE(X, X, X, X)
            || swizzle == VKD3D_SHADER_SWIZZLE(Y, Y, Y, Y)
            || swizzle == VKD3D_SHADER_SWIZZLE(Z, Z, Z, Z)
            || swizzle == VKD3D_SHADER_SWIZZLE(W, W, W, W))
        return swizzle;

    for (unsigned int dst_component = 0; dst_component < VKD3D_VEC4_SIZE; ++dst_component)
    {
        if (writemask & (1u << dst_component))
            vsir_swizzle_set_component(&ret, dst_component, vsir_swizzle_get_component(swizzle, src_component++));
    }
    return ret;
}

static void vsir_remap_immconst(struct vsir_src_operand *src, unsigned int writemask)
{
    union vsir_immediate_constant prev = src->reg.u;
    unsigned int src_component = 0;

    for (unsigned int dst_component = 0; dst_component < VKD3D_VEC4_SIZE; ++dst_component)
    {
        if (writemask & (1u << dst_component))
            src->reg.u.immconst_u32[dst_component] = prev.immconst_u32[src_component++];
    }
}

static void vsir_remap_immconst64(struct vsir_src_operand *src, unsigned int writemask)
{
    if (writemask == (VKD3DSP_WRITEMASK_2 | VKD3DSP_WRITEMASK_3))
        src->reg.u.immconst_u64[1] = src->reg.u.immconst_u64[0];
}

static bool vsir_opcode_is_double(enum vkd3d_shader_opcode opcode)
{
    switch (opcode)
    {
        case VSIR_OP_DADD:
        case VSIR_OP_DDIV:
        case VSIR_OP_DFMA:
        case VSIR_OP_DMAX:
        case VSIR_OP_DMIN:
        case VSIR_OP_DMOV:
        case VSIR_OP_DMOVC:
        case VSIR_OP_DMUL:
        case VSIR_OP_DRCP:
        case VSIR_OP_DEQO:
        case VSIR_OP_DGEO:
        case VSIR_OP_DLT:
        case VSIR_OP_DNE:
        case VSIR_OP_DTOF:
        case VSIR_OP_DTOI:
        case VSIR_OP_DTOU:
        case VSIR_OP_FTOD:
            return true;

        default:
            return false;
    }
}

static void temp_allocator_set_dst(struct temp_allocator *allocator,
        struct vsir_dst_operand *dst, const struct vkd3d_shader_instruction *ins)
{
    struct temp_allocator_reg *reg;
    uint32_t remapped_mask;

    for (unsigned int k = 0; k < dst->reg.idx_count; ++k)
    {
        if (dst->reg.idx[k].rel_addr)
            temp_allocator_set_src(allocator, dst->reg.idx[k].rel_addr);
    }

    if (dst->reg.type == VSIR_REGISTER_SSA)
        reg = &allocator->ssa_regs[dst->reg.idx[0].offset];
    else if (dst->reg.type == VSIR_REGISTER_TEMP)
        reg = &allocator->temp_regs[dst->reg.idx[0].offset];
    else
        return;

    dst->reg.type = VSIR_REGISTER_TEMP;
    dst->reg.dimension = VSIR_DIMENSION_VEC4;
    dst->reg.idx[0].offset = reg->temp_id;

    if (reg->fixed_mask)
    {
        VKD3D_ASSERT((reg->allocated_mask & dst->write_mask) == dst->write_mask);
        return;
    }

    remapped_mask = vsir_combine_write_masks(reg->allocated_mask, dst->write_mask);
    VKD3D_ASSERT(vkd3d_popcount(remapped_mask) == vkd3d_popcount(dst->write_mask));

    if (dst->write_mask != remapped_mask)
    {
        dst->write_mask = remapped_mask;

        if (vsir_opcode_is_double(ins->opcode))
        {
            vkd3d_shader_error(allocator->message_context, &ins->location,
                    VKD3D_SHADER_ERROR_VSIR_NOT_IMPLEMENTED, "Doubles are not currently handled.");
            allocator->result = VKD3D_ERROR_NOT_IMPLEMENTED;
        }

        for (unsigned int i = 0; i < ins->src_count; ++i)
        {
            struct vsir_src_operand *src = &ins->src[i];

            if (vsir_src_is_masked(ins->opcode, i))
            {
                if (src->reg.type == VSIR_REGISTER_IMMCONST)
                    vsir_remap_immconst(src, reg->allocated_mask);
                else if (src->reg.type == VSIR_REGISTER_IMMCONST64)
                    vsir_remap_immconst64(src, reg->allocated_mask);
                else
                    src->swizzle = vsir_map_swizzle(src->swizzle, reg->allocated_mask);
            }
        }
    }
}

static int temp_allocate_compare_open(const void *ptr1, const void *ptr2)
{
    const struct temp_allocator_reg * const *reg1 = ptr1, * const *reg2 = ptr2;
    int ret;

    if ((ret = vkd3d_u32_compare((*reg1)->force_first, (*reg2)->force_first)))
        return -ret;
    if ((ret = vkd3d_u32_compare((*reg1)->liveness_reg->first_write, (*reg2)->liveness_reg->first_write)))
        return ret;
    if ((ret = vkd3d_u32_compare((*reg1)->liveness_reg->last_access, (*reg2)->liveness_reg->last_access)))
        return ret;
    return 0;
}

static int temp_allocate_compare_close(const void *ptr1, const void *ptr2)
{
    const struct temp_allocator_reg * const *reg1 = ptr1, * const *reg2 = ptr2;
    int ret;

    if ((ret = vkd3d_u32_compare((*reg1)->liveness_reg->last_access, (*reg2)->liveness_reg->last_access)))
        return ret;
    return vkd3d_u32_compare((*reg1)->liveness_reg->first_write, (*reg2)->liveness_reg->first_write);
}

static const char *debug_temp_allocator_reg(const struct temp_allocator_reg *reg)
{
    return vkd3d_dbg_sprintf("%s%u", reg->type == VSIR_REGISTER_SSA ? "sr" : "r", reg->idx);
}

/* WINESKIN: with "register_class", values used only as integers get registers of their own, and all other values
 * the rest. A register then holds one kind of value, which a backend can declare with that type (wined3d's GLSL
 * declares integer registers as ivec4 or uvec4): bit casts are left only where a value really changes its kind. Apple's
 * GLSL compiler spends time quadratic in a program's operations, and every cast is one. */
static void temp_allocator_open_register(struct temp_allocator *allocator, struct temp_allocator_reg *reg)
{
    const size_t reg_count = allocator->ssa_count + allocator->temp_count;
    const struct liveness_tracker_reg *liveness_reg = reg->liveness_reg;
    uint8_t *current_allocation = allocator->current_allocation;
    uint8_t *register_class = allocator->register_class;
    uint8_t value_class;
    size_t i;

    if (!liveness_reg->written)
        return;

    value_class = liveness_reg->classes == TEMP_CLASS_INTEGER ? TEMP_CLASS_INTEGER : TEMP_CLASS_FLOAT;
    for (i = 0; i < reg_count; ++i)
    {
        const uint8_t available_mask = ~current_allocation[i] & 0xf;

        if (register_class && register_class[i] && register_class[i] != value_class)
            continue;

        if (liveness_reg->fixed_mask)
        {
            if ((available_mask & liveness_reg->mask) == liveness_reg->mask)
            {
                reg->temp_id = i;
                reg->allocated_mask = liveness_reg->mask;
                reg->fixed_mask = true;
                current_allocation[i] |= reg->allocated_mask;
                if (register_class)
                    register_class[i] = value_class;
                allocator->new_temp_count = max(allocator->new_temp_count, i + 1);
                TRACE("Allocated r%u%s for %s (liveness %u-%u).\n",
                        reg->temp_id, debug_vsir_writemask(reg->allocated_mask),
                        debug_temp_allocator_reg(reg), liveness_reg->first_write, liveness_reg->last_access);
                break;
            }
        }
        else
        {
            /* For SSA values the mask is always zero-based and contiguous.
             * For TEMP values we assume the register was allocated that way,
             * but it may only be partially used.
             * We currently only handle cases where the mask is zero-based and
             * contiguous, so we need to fill in the missing components to
             * ensure this. */
            uint8_t mask = 0;

            if (liveness_reg->mask)
                mask = (1u << (vkd3d_log2i(liveness_reg->mask) + 1)) - 1;
            if (vkd3d_popcount(available_mask) >= vkd3d_popcount(mask))
            {
                if (mask != liveness_reg->mask)
                    WARN("Allocating a mask %#x with used components %#x; this is not optimized.\n",
                            mask, liveness_reg->mask);

                reg->temp_id = i;
                reg->allocated_mask = vsir_combine_write_masks(available_mask, mask);
                reg->fixed_mask = false;
                current_allocation[i] |= reg->allocated_mask;
                if (register_class)
                    register_class[i] = value_class;
                allocator->new_temp_count = max(allocator->new_temp_count, i + 1);
                TRACE("Allocated r%u%s for %s (liveness %u-%u).\n",
                        reg->temp_id, debug_vsir_writemask(reg->allocated_mask),
                        debug_temp_allocator_reg(reg), liveness_reg->first_write, liveness_reg->last_access);
                break;
            }
        }
    }

    VKD3D_ASSERT(i < reg_count);
}

static void temp_allocator_close_register(struct temp_allocator *allocator, struct temp_allocator_reg *reg)
{
    const struct liveness_tracker_reg *liveness_reg = reg->liveness_reg;

    if (!liveness_reg->written)
        return;

    TRACE("Register %s (liveness %u-%u) reaches end of life.\n",
            debug_temp_allocator_reg(reg), liveness_reg->first_write, liveness_reg->last_access);

    allocator->current_allocation[reg->temp_id] &= ~reg->allocated_mask;
}

/* Compute the allocation map. Each register is modeled as a time interval
 * spanning from `first_write' to `last_access'. We simulate scanning through
 * all the intervals in time order, keeping the set of currently allocated
 * registers as a bit map: each time we open an interval (i.e., hit its
 * `first_write' time) we allocate it to the first available register scanning
 * the current state; each time we close an interval (i.e., hit its
 * `last_access' time) we unset the corresponding bits.
 *
 * In general at any given time we first process all intervals to be closed and
 * then all intervals to be opened at that time. This models the fact that an
 * instruction can write to a register which it also reads from, and the write
 * won't interfere with the read. In other words, first all reads are
 * performed, then the instruction is executed, then the writes are performed.
 *
 * There is a corner case exception, though: the case of degenerate intervals
 * that are opened and closed at the same time. This corresponds to registers
 * that are written and then never read, which in principle shouldn't exist
 * because they make no sense. However it's better to be robust, and we support
 * them anyway.
 *
 * So that's what we do:
 *  - First all non-degenerate closes are processed.
 *  - Then all degenerate opens are processed, because we cannot close them
 *    before having opened them.
 *  - Then all non-degenerate opens are processed: this has to happens before
 *    the degenerate intervals are closed, because they need to be allocated to
 *    different registers.
 *  - Then all degenerate closes are processed.
 *
 * This is effected with a few different strategies:
 *  - In the open order, registers are primarily sorted by `first_write' and
 *    secondarily by `last_access'. This way degenerate registers are always
 *    opened before non-degenerate ones with the same `first_write' time.
 *  - In the close order, registers are primarily sorted by `last_access' and
 *    secondarily by `first_write'. This way non-degenerate registers are
 *    always closed before degenerate ones with the same `last_access' time.
 *  - There is a scheduling algorithm that decides at each iteration whether to
 *    open or close a register. See details below.
 *
 * TODO: the algorithm could be further optimized by keeping a few pointers to
 * the first position in `current_allocation' that has at least one (or two,
 * three and four) available components, so we don't always have to scan from
 * the beginning.
 */
static enum vkd3d_result temp_allocator_compute_allocation_map(struct temp_allocator *allocator,
        const struct liveness_tracker *liveness)
{
    const size_t reg_count = allocator->ssa_count + allocator->temp_count;
    struct temp_allocator_reg **open_order = NULL, **close_order = NULL;
    size_t i, pos_open = 0, pos_close = 0;

    /* In the worst-case scenario each of the `reg_count' registers to be
     * processed requires its own allocation. We should never exceed that
     * amount. */
    if (!(allocator->current_allocation = vkd3d_calloc(reg_count, sizeof(*allocator->current_allocation)))
            || !(open_order = vkd3d_calloc(reg_count, sizeof(*open_order)))
            || !(close_order = vkd3d_calloc(reg_count, sizeof(*close_order)))
            || (allocator->separate_classes
            && !(allocator->register_class = vkd3d_calloc(reg_count, sizeof(*allocator->register_class)))))
    {
        vkd3d_free(close_order);
        vkd3d_free(open_order);
        vkd3d_free(allocator->current_allocation);
        return VKD3D_ERROR_OUT_OF_MEMORY;
    }

    for (i = 0; i < reg_count; ++i)
    {
        struct temp_allocator_reg *reg = &allocator->ssa_regs[i];

        if (i < allocator->ssa_count)
        {
            reg->type = VSIR_REGISTER_SSA;
            reg->idx = i;
        }
        else
        {
            reg->type = VSIR_REGISTER_TEMP;
            reg->idx = i - allocator->ssa_count;

            /* For SM 1.x ps we need to ensure that r0 is reallocated to itself,
             * because it doubles as the output register. To do so we
             * artificially make it alive for the whole program and make it
             * compare before anything else. */
            if (reg->idx == 0 && allocator->ps_1_x)
            {
                reg->force_first = true;
                liveness->ssa_regs[i].first_write = 0;
                liveness->ssa_regs[i].last_access = UINT_MAX;
            }
        }

        reg->liveness_reg = &liveness->ssa_regs[i];
        open_order[i] = reg;
        close_order[i] = reg;
    }

    qsort(open_order, reg_count, sizeof(*open_order), temp_allocate_compare_open);
    qsort(close_order, reg_count, sizeof(*open_order), temp_allocate_compare_close);

    for (;;)
    {
        struct temp_allocator_reg *reg_open = NULL, *reg_close = NULL;
        bool do_open;

        if (pos_open < reg_count)
            reg_open = open_order[pos_open];
        if (pos_close < reg_count)
            reg_close = close_order[pos_close];

        /* We cannot close all the registers before we finish opening them. */
        VKD3D_ASSERT(!(reg_open && !reg_close));

        /* We finished closing registers, nothing to do any more. */
        if (!reg_close)
            break;
        /* There is nothing to open, so we just close. */
        else if (!reg_open)
            do_open = false;
        /* The next open event happens before the next close event, so we open. */
        else if (reg_open->liveness_reg->first_write < reg_close->liveness_reg->last_access)
            do_open = true;
        /* The other way around, we close. */
        else if (reg_close->liveness_reg->last_access < reg_open->liveness_reg->first_write)
            do_open = false;
        /* Ok, now we have both an open and a close happening at the same time.
         * According to the strategy above, if the interval to close is
         * non-degenerate, then we process it. */
        else if (reg_close->liveness_reg->first_write < reg_close->liveness_reg->last_access)
            do_open = false;
        /* Otherwise the interval to close is degenerate, and therefore we first
         * open whatever needs to be opened. */
        else
            do_open = true;

        if (do_open)
        {
            temp_allocator_open_register(allocator, reg_open);
            ++pos_open;
        }
        else
        {
            temp_allocator_close_register(allocator, reg_close);
            ++pos_close;
        }
    }

    vkd3d_free(close_order);
    vkd3d_free(open_order);
    vkd3d_free(allocator->current_allocation);
    vkd3d_free(allocator->register_class);
    allocator->register_class = NULL;
    return VKD3D_OK;
}

/* This pass does two things:
 *
 * - converts SSA registers (sr#) into temp registers (r#);
 *
 * - contracts temp registers with non-overlapping ranges by reallocating them
 *   into the same register.
 *
 * These are done at the same time so that SSA and temp registers with
 * non-overlapping liveness can share the same register.
 *
 * The temp contraction is not particularly sophisticated. In particular, it
 * does not detect cases where a single temp register has multiple disjoint
 * ranges of liveness, and it also assumes that the components used by a single
 * registers is zero-based and contiguous.
 * The intent for temp contraction is that HLSL will output each distinct
 * variable to a unique temp ID. */
static enum vkd3d_result vsir_allocate_temp_registers(struct vsir_program *program,
        struct vkd3d_shader_message_context *message_context, bool separate_classes)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct temp_allocator allocator = {0};
    struct vkd3d_shader_instruction *ins;
    struct temp_allocator_reg *regs;
    struct liveness_tracker tracker;
    enum vkd3d_result ret;

    if (!program->ssa_count && !program->temp_count)
        return VKD3D_OK;

    if ((ret = track_liveness(program, &tracker, separate_classes)))
        return ret;

    if (!(regs = vkd3d_calloc(program->ssa_count + program->temp_count, sizeof(*regs))))
    {
        liveness_tracker_cleanup(&tracker);
        return VKD3D_ERROR_OUT_OF_MEMORY;
    }
    allocator.message_context = message_context;
    allocator.ssa_count = program->ssa_count;
    allocator.temp_count = program->temp_count;
    allocator.ssa_regs = regs;
    allocator.temp_regs = regs + program->ssa_count;
    allocator.new_temp_count = 0;

    if (program->shader_version.type == VKD3D_SHADER_TYPE_PIXEL && program->shader_version.major < 2)
        allocator.ps_1_x = true;
    /* WINESKIN: see temp_allocator_open_register(). */
    allocator.separate_classes = separate_classes;

    if ((ret = temp_allocator_compute_allocation_map(&allocator, &tracker)) < 0)
    {
        liveness_tracker_cleanup(&tracker);
        vkd3d_free(regs);
        return ret;
    }

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        /* Make sure we do the srcs first; setting the dst writemask may need
         * to remap their swizzles. */
        for (unsigned int j = 0; j < ins->src_count; ++j)
            temp_allocator_set_src(&allocator, &ins->src[j]);
        for (unsigned int j = 0; j < ins->dst_count; ++j)
            temp_allocator_set_dst(&allocator, &ins->dst[j], ins);
    }

    program->ssa_count = 0;
    program->temp_count = allocator.new_temp_count;

    vkd3d_free(regs);
    liveness_tracker_cleanup(&tracker);

    return allocator.result;
}

/* Rewrite dcl_temps to reflect the new temp count.
 * Note that dcl_temps appears once per phase, and should reflect only the
 * number of temps needed by that phase.
 * Therefore we iterate backwards through the shader, finding the maximum
 * register used by any instruction, update the dcl_temps at the beginning
 * of each phase, and then reset the temp count back to 0 for the next
 * phase (if any). */
static enum vkd3d_result vsir_update_dcl_temps(struct vsir_program *program,
        struct vkd3d_shader_message_context *message_context)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct vkd3d_shader_location location;
    struct vkd3d_shader_instruction *ins;
    unsigned int temp_count = 0;

    if (program->shader_version.major < 4)
        return VKD3D_OK;

    for (ins = vsir_program_iterator_tail(&it); ins; ins = vsir_program_iterator_prev(&it))
    {
        location = ins->location;

        if (ins->opcode == VSIR_OP_DCL_TEMPS)
        {
            ins->declaration.count = temp_count;
            temp_count = 0;
            continue;
        }

        if (temp_count && (ins->opcode == VSIR_OP_HS_CONTROL_POINT_PHASE
                || ins->opcode == VSIR_OP_HS_FORK_PHASE
                || ins->opcode == VSIR_OP_HS_JOIN_PHASE))
        {
            /* The phase didn't have a dcl_temps instruction, but we added
             * temps here, so we need to insert one. */
            if (!vsir_program_iterator_insert_after(&it, 1))
                return VKD3D_ERROR_OUT_OF_MEMORY;

            ins = vsir_program_iterator_next(&it);
            vsir_instruction_init(ins, &location, VSIR_OP_DCL_TEMPS);
            ins->declaration.count = temp_count;
            temp_count = 0;
            continue;
        }

        for (unsigned int j = 0; j < ins->src_count; ++j)
        {
            if (ins->src[j].reg.type == VSIR_REGISTER_TEMP)
                temp_count = max(temp_count, ins->src[j].reg.idx[0].offset + 1);
        }

        for (unsigned int j = 0; j < ins->dst_count; ++j)
        {
            if (ins->dst[j].reg.type == VSIR_REGISTER_TEMP)
                temp_count = max(temp_count, ins->dst[j].reg.idx[0].offset + 1);
        }
    }

    if (temp_count)
    {
        ins = vsir_program_iterator_head(&it);
        location = ins->location;

        if (!(ins = vsir_program_iterator_insert_before_and_move(&it, 1)))
            return VKD3D_ERROR_OUT_OF_MEMORY;

        vsir_instruction_init(ins, &location, VSIR_OP_DCL_TEMPS);
        ins->declaration.count = temp_count;
    }

    return VKD3D_OK;
}

struct validation_context
{
    struct vkd3d_shader_message_context *message_context;
    const struct vsir_program *program;
    size_t instruction_idx;
    struct vkd3d_shader_location location;
    bool invalid_instruction_idx;
    enum vkd3d_result status;
    bool dcl_temps_found;
    enum vkd3d_shader_opcode phase;
    bool inside_block;

    struct validation_context_temp_data
    {
        enum vsir_dimension dimension;
        size_t first_seen;
    } *temps;

    struct validation_context_ssa_data
    {
        enum vsir_dimension dimension;
        enum vsir_data_type data_type;
        size_t first_seen;
        uint32_t write_mask;
        uint32_t read_mask;
        size_t first_assigned;
    } *ssas;

    enum vkd3d_shader_opcode *blocks;
    size_t depth;
    size_t blocks_capacity;

    unsigned int outer_tess_idxs[4];
    unsigned int inner_tess_idxs[2];

    struct validation_context_signature_data
    {
        struct validation_context_signature_stream_data
        {
            struct validation_context_signature_register_data
            {
                struct validation_context_signature_component_data
                {
                    const struct vsir_signature_element *element;
                } components[VKD3D_VEC4_SIZE];
            } registers[MAX_REG_OUTPUT];
        } streams[VKD3D_MAX_STREAM_COUNT];
    } input_signature_data, output_signature_data, patch_constant_signature_data;
};

#define validator_error(ctx, error, ...) \
        validator_error_(ctx, error, __FUNCTION__, __VA_ARGS__)
static void VKD3D_PRINTF_FUNC(4, 5) validator_error_(struct validation_context *ctx,
        enum vkd3d_shader_error error, const char *function, const char *format, ...)
{
    struct vkd3d_string_buffer buf;
    va_list args;

    vkd3d_string_buffer_init(&buf);

    va_start(args, format);
    vkd3d_string_buffer_vprintf(&buf, format, args);
    va_end(args);

    if (ctx->invalid_instruction_idx)
    {
        vkd3d_shader_error_(ctx->message_context, &ctx->location, error, function, "%s", buf.buffer);
        WARN("VSIR validation error: %s\n", buf.buffer);
    }
    else
    {
        vkd3d_shader_error_(ctx->message_context, &ctx->location, error, function,
                "instruction %zu: %s", ctx->instruction_idx + 1, buf.buffer);
        WARN("VSIR validation error: instruction %zu: %s\n", ctx->instruction_idx + 1, buf.buffer);
    }

    vkd3d_string_buffer_cleanup(&buf);

    if (!ctx->status)
        ctx->status = VKD3D_ERROR_INVALID_SHADER;
}

static void vsir_validate_register_without_indices(struct validation_context *ctx, const struct vsir_operand *reg)
{
    if (reg->idx_count != 0)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX_COUNT,
                "Invalid index count %u for a register of type %#x.",
                reg->idx_count, reg->type);
}

enum vsir_signature_type
{
    SIGNATURE_TYPE_INPUT,
    SIGNATURE_TYPE_OUTPUT,
    SIGNATURE_TYPE_PATCH_CONSTANT,
};

enum vsir_io_reg_type
{
    REG_V,
    REG_O,
    REG_VPC,
    REG_VICP,
    REG_VOCP,
    REG_COUNT,
};

enum vsir_phase
{
    PHASE_NONE,
    PHASE_CONTROL_POINT,
    PHASE_FORK,
    PHASE_JOIN,
    PHASE_COUNT,
};

struct vsir_io_register_data
{
    unsigned int flags;
    enum vsir_signature_type signature_type;
    const struct vsir_signature *signature;
    unsigned int control_point_count;
};

enum
{
    INPUT_BIT = (1u << 0),
    OUTPUT_BIT = (1u << 1),
    CONTROL_POINT_BIT = (1u << 2),
};

static const struct vsir_io_register_data vsir_sm4_io_register_data
        [VKD3D_SHADER_TYPE_GRAPHICS_COUNT][PHASE_COUNT][REG_COUNT] =
{
    [VKD3D_SHADER_TYPE_PIXEL][PHASE_NONE] =
    {
        [REG_V] = {INPUT_BIT, SIGNATURE_TYPE_INPUT},
        [REG_O] = {OUTPUT_BIT, SIGNATURE_TYPE_OUTPUT},
    },
    [VKD3D_SHADER_TYPE_VERTEX][PHASE_NONE] =
    {
        [REG_V] = {INPUT_BIT, SIGNATURE_TYPE_INPUT},
        [REG_O] = {OUTPUT_BIT, SIGNATURE_TYPE_OUTPUT},
    },
    [VKD3D_SHADER_TYPE_GEOMETRY][PHASE_NONE] =
    {
        [REG_V] = {INPUT_BIT | CONTROL_POINT_BIT, SIGNATURE_TYPE_INPUT},
        [REG_O] = {OUTPUT_BIT, SIGNATURE_TYPE_OUTPUT},
    },
    [VKD3D_SHADER_TYPE_HULL][PHASE_CONTROL_POINT] =
    {
        [REG_V] = {INPUT_BIT | CONTROL_POINT_BIT, SIGNATURE_TYPE_INPUT},
        [REG_O] = {OUTPUT_BIT, SIGNATURE_TYPE_OUTPUT},
    },
    [VKD3D_SHADER_TYPE_HULL][PHASE_FORK] =
    {
        [REG_VICP] = {INPUT_BIT | CONTROL_POINT_BIT, SIGNATURE_TYPE_INPUT},
        [REG_VOCP] = {INPUT_BIT | CONTROL_POINT_BIT, SIGNATURE_TYPE_OUTPUT},
        /* According to MSDN, vpc is not allowed in fork phases. However we
         * don't really distinguish between fork and join phases, so we
         * allow it. */
        [REG_VPC] = {INPUT_BIT, SIGNATURE_TYPE_PATCH_CONSTANT},
        [REG_O] = {OUTPUT_BIT, SIGNATURE_TYPE_PATCH_CONSTANT},
    },
    [VKD3D_SHADER_TYPE_HULL][PHASE_JOIN] =
    {
        [REG_VICP] = {INPUT_BIT | CONTROL_POINT_BIT, SIGNATURE_TYPE_INPUT},
        [REG_VOCP] = {INPUT_BIT | CONTROL_POINT_BIT, SIGNATURE_TYPE_OUTPUT},
        [REG_VPC] = {INPUT_BIT, SIGNATURE_TYPE_PATCH_CONSTANT},
        [REG_O] = {OUTPUT_BIT, SIGNATURE_TYPE_PATCH_CONSTANT},
    },
    [VKD3D_SHADER_TYPE_DOMAIN][PHASE_NONE] =
    {
        [REG_VICP] = {INPUT_BIT | CONTROL_POINT_BIT, SIGNATURE_TYPE_INPUT},
        [REG_VPC] = {INPUT_BIT, SIGNATURE_TYPE_PATCH_CONSTANT},
        [REG_O] = {OUTPUT_BIT, SIGNATURE_TYPE_OUTPUT},
    },
};

static const struct vsir_io_register_data vsir_sm6_io_register_data
        [VKD3D_SHADER_TYPE_GRAPHICS_COUNT][PHASE_COUNT][REG_COUNT] =
{
    [VKD3D_SHADER_TYPE_PIXEL][PHASE_NONE] =
    {
        [REG_V] = {INPUT_BIT, SIGNATURE_TYPE_INPUT},
        [REG_O] = {OUTPUT_BIT, SIGNATURE_TYPE_OUTPUT},
    },
    [VKD3D_SHADER_TYPE_VERTEX][PHASE_NONE] =
    {
        [REG_V] = {INPUT_BIT, SIGNATURE_TYPE_INPUT},
        [REG_O] = {OUTPUT_BIT, SIGNATURE_TYPE_OUTPUT},
    },
    [VKD3D_SHADER_TYPE_GEOMETRY][PHASE_NONE] =
    {
        [REG_V] = {INPUT_BIT | CONTROL_POINT_BIT, SIGNATURE_TYPE_INPUT},
        [REG_O] = {OUTPUT_BIT, SIGNATURE_TYPE_OUTPUT},
    },
    [VKD3D_SHADER_TYPE_HULL][PHASE_CONTROL_POINT] =
    {
        [REG_V] = {INPUT_BIT | CONTROL_POINT_BIT, SIGNATURE_TYPE_INPUT},
        [REG_O] = {OUTPUT_BIT | CONTROL_POINT_BIT, SIGNATURE_TYPE_OUTPUT},
    },
    [VKD3D_SHADER_TYPE_HULL][PHASE_FORK] =
    {
        [REG_V] = {INPUT_BIT | CONTROL_POINT_BIT, SIGNATURE_TYPE_INPUT},
        [REG_O] = {INPUT_BIT | CONTROL_POINT_BIT, SIGNATURE_TYPE_OUTPUT},
        [REG_VPC] = {INPUT_BIT | OUTPUT_BIT, SIGNATURE_TYPE_PATCH_CONSTANT},
    },
    [VKD3D_SHADER_TYPE_HULL][PHASE_JOIN] =
    {
        [REG_V] = {INPUT_BIT | CONTROL_POINT_BIT, SIGNATURE_TYPE_INPUT},
        [REG_O] = {INPUT_BIT | CONTROL_POINT_BIT, SIGNATURE_TYPE_OUTPUT},
        [REG_VPC] = {INPUT_BIT | OUTPUT_BIT, SIGNATURE_TYPE_PATCH_CONSTANT},
    },
    [VKD3D_SHADER_TYPE_DOMAIN][PHASE_NONE] =
    {
        [REG_V] = {INPUT_BIT | CONTROL_POINT_BIT, SIGNATURE_TYPE_INPUT},
        [REG_VPC] = {INPUT_BIT, SIGNATURE_TYPE_PATCH_CONSTANT},
        [REG_O] = {OUTPUT_BIT, SIGNATURE_TYPE_OUTPUT},
    },
};

static const bool vsir_get_io_register_data(struct validation_context *ctx,
        enum vsir_register_type register_type, struct vsir_io_register_data *data)
{
    const struct vsir_io_register_data (*signature_register_data)
            [VKD3D_SHADER_TYPE_GRAPHICS_COUNT][PHASE_COUNT][REG_COUNT];
    enum vsir_io_reg_type io_reg_type;
    enum vsir_phase phase;

    if (ctx->program->shader_version.type >= ARRAY_SIZE(*signature_register_data))
        return NULL;

    if (ctx->program->normalisation_level >= VSIR_NORMALISED_SM6)
        signature_register_data = &vsir_sm6_io_register_data;
    else
        signature_register_data = &vsir_sm4_io_register_data;

    switch (register_type)
    {
        case VSIR_REGISTER_INPUT:           io_reg_type = REG_V; break;
        case VSIR_REGISTER_OUTPUT:          io_reg_type = REG_O; break;
        case VSIR_REGISTER_INCONTROLPOINT:  io_reg_type = REG_VICP; break;
        case VSIR_REGISTER_OUTCONTROLPOINT: io_reg_type = REG_VOCP; break;
        case VSIR_REGISTER_PATCHCONST:      io_reg_type = REG_VPC; break;

        default:
            return NULL;
    }

    switch (ctx->phase)
    {
        case VSIR_OP_HS_CONTROL_POINT_PHASE: phase = PHASE_CONTROL_POINT; break;
        case VSIR_OP_HS_FORK_PHASE:          phase = PHASE_FORK; break;
        case VSIR_OP_HS_JOIN_PHASE:          phase = PHASE_JOIN; break;
        case VSIR_OP_INVALID:                phase = PHASE_NONE; break;

        default:
            vkd3d_unreachable();
    }

    *data = (*signature_register_data)[ctx->program->shader_version.type][phase][io_reg_type];

    if (!(data->flags & (INPUT_BIT | OUTPUT_BIT)))
        return false;

    /* VSIR_NORMALISED_HULL_CONTROL_POINT_IO differs from VSIR_NORMALISED_SM4
     * for just a single flag. So we don't keep a whole copy of it, but just
     * patch SM4 when needed. */
    if (ctx->program->normalisation_level == VSIR_NORMALISED_HULL_CONTROL_POINT_IO
            && ctx->program->shader_version.type == VKD3D_SHADER_TYPE_HULL
            && phase == PHASE_CONTROL_POINT && io_reg_type == REG_O)
    {
        VKD3D_ASSERT(!(data->flags & CONTROL_POINT_BIT));
        data->flags |= CONTROL_POINT_BIT;
    }

    switch (data->signature_type)
    {
        case SIGNATURE_TYPE_INPUT:
            data->signature = &ctx->program->input_signature;
            data->control_point_count = ctx->program->input_control_point_count;
            return true;

        case SIGNATURE_TYPE_OUTPUT:
            data->signature = &ctx->program->output_signature;
            data->control_point_count = ctx->program->output_control_point_count;
            return true;

        case SIGNATURE_TYPE_PATCH_CONSTANT:
            data->signature = &ctx->program->patch_constant_signature;
            return true;

        default:
            vkd3d_unreachable();
    }
}

static void vsir_validate_io_register(struct validation_context *ctx, const struct vsir_operand *reg)
{
    unsigned int control_point_index, control_point_count;
    struct vsir_io_register_data io_reg_data;
    const struct vsir_signature *signature;
    bool has_control_point;

    if (!vsir_get_io_register_data(ctx, reg->type, &io_reg_data))
    {
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_REGISTER_TYPE,
                "Invalid usage of register type %#x.", reg->type);
        return;
    }

    signature = io_reg_data.signature;
    has_control_point = io_reg_data.flags & CONTROL_POINT_BIT;
    control_point_count = io_reg_data.control_point_count;

    if (ctx->program->normalisation_level < VSIR_NORMALISED_SM6)
    {
        /* Indices are [register] or [control point, register]. Both are
         * allowed to have a relative address. */
        unsigned int expected_idx_count = 1 + !!has_control_point;

        control_point_index = 0;

        if (reg->idx_count != expected_idx_count)
        {
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX_COUNT,
                    "Invalid index count %u for a register of type %#x.",
                    reg->idx_count, reg->type);
            return;
        }
    }
    else
    {
        struct vsir_signature_element *element;
        unsigned int expected_idx_count;
        unsigned int signature_idx;
        bool is_array = false;

        /* If the signature element is not an array, indices are
         * [signature] or [control point, signature]. If the signature
         * element is an array, indices are [array, signature] or
         * [array, control point, signature]. In any case `signature' is
         * not allowed to have a relative address, while the others are.
         */
        if (reg->idx_count < 1)
        {
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX_COUNT,
                    "Invalid index count %u for a register of type %#x.",
                    reg->idx_count, reg->type);
            return;
        }

        if (reg->idx[reg->idx_count - 1].rel_addr)
        {
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX,
                    "Non-NULL relative address for the signature index of a register of type %#x.",
                    reg->type);
            return;
        }

        signature_idx = reg->idx[reg->idx_count - 1].offset;

        if (signature_idx >= signature->element_count)
        {
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX,
                    "Signature index %u exceeds the signature size %u in a register of type %#x.",
                    signature_idx, signature->element_count, reg->type);
            return;
        }

        element = &signature->elements[signature_idx];
        is_array = vsir_signature_element_is_array(element, &ctx->program->normalisation_flags);

        expected_idx_count = 1 + !!has_control_point + !!is_array;
        control_point_index = !!is_array;

        if (reg->idx_count != expected_idx_count)
        {
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX_COUNT,
                    "Invalid index count %u for a register of type %#x.",
                    reg->idx_count, reg->type);
            return;
        }

        if (is_array && !reg->idx[0].rel_addr && reg->idx[0].offset >= element->register_count)
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX,
                    "Array index %u exceeds the signature element register count %u in a register of type %#x.",
                    reg->idx[0].offset, element->register_count, reg->type);
    }

    if (has_control_point && !reg->idx[control_point_index].rel_addr
            && reg->idx[control_point_index].offset >= control_point_count)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX,
                "Control point index %u exceeds the control point count %u in a register of type %#x.",
                reg->idx[control_point_index].offset, control_point_count, reg->type);
}

static void vsir_validate_texture_register(struct validation_context *ctx, const struct vsir_operand *reg)
{
    const struct vkd3d_shader_version *version = &ctx->program->shader_version;
    uint32_t idx;

    if (version->type != VKD3D_SHADER_TYPE_PIXEL)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_REGISTER_TYPE,
                "TEXTURE registers cannot be used in shader type %#x.", version->type);

    if (reg->idx_count != 1)
    {
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX_COUNT,
                "Invalid index count %u for a TEXTURE register.", reg->idx_count);
        return;
    }

    if (reg->idx[0].rel_addr)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX,
                "Non-NULL relative address for a TEXTURE register.");

    if (version->major >= 3)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_REGISTER_TYPE,
                "TEXTURE registers cannot be used in version %u.%u.", version->major, version->minor);

    idx = reg->idx[0].offset;
    if (idx >= 8 || (vkd3d_shader_ver_le(version, 1, 4) && idx >= 6)
            || (vkd3d_shader_ver_le(version, 1, 3) && idx >= 4))
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX,
                "Register t%u exceeds limits for version %u.%u.", idx, version->major, version->minor);
}

static void vsir_validate_temp_register(struct validation_context *ctx, const struct vsir_operand *reg)
{
    struct validation_context_temp_data *data;

    if (reg->idx_count != 1)
    {
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX_COUNT,
                "Invalid index count %u for a TEMP register.",
                reg->idx_count);
        return;
    }

    if (reg->idx[0].rel_addr)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX,
                "Non-NULL relative address for a TEMP register.");

    if (reg->idx[0].offset >= ctx->program->temp_count)
    {
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX,
                "TEMP register index %u exceeds the maximum count %u.",
                reg->idx[0].offset, ctx->program->temp_count);
        return;
    }

    data = &ctx->temps[reg->idx[0].offset];

    if (reg->dimension == VSIR_DIMENSION_NONE)
    {
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_DIMENSION,
                "Invalid dimension NONE for a TEMP register.");
        return;
    }

    /* TEMP registers can be scalar or vec4, provided that
     * each individual register always appears with the same
     * dimension. */
    if (data->dimension == VSIR_DIMENSION_NONE)
    {
        data->dimension = reg->dimension;
        data->first_seen = ctx->instruction_idx;
    }
    else if (data->dimension != reg->dimension)
    {
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_DIMENSION,
                "Invalid dimension %#x for a TEMP register: "
                "it has already been seen with dimension %#x at instruction %zu.",
                reg->dimension, data->dimension, data->first_seen);
    }
}

static void vsir_validate_rastout_register(struct validation_context *ctx, const struct vsir_operand *reg)
{
    if (reg->idx_count != 1)
    {
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX_COUNT,
                "Invalid index count %u for a RASTOUT register.",
                reg->idx_count);
        return;
    }

    if (reg->idx[0].rel_addr)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX,
                "Non-NULL relative address for a RASTOUT register.");

    if (reg->idx[0].offset >= 3)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX,
                "Invalid offset for a RASTOUT register.");
}

static void vsir_validate_misctype_register(struct validation_context *ctx, const struct vsir_operand *reg)
{
    if (reg->idx_count != 1)
    {
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX_COUNT,
                "Invalid index count %u for a MISCTYPE register.",
                reg->idx_count);
        return;
    }

    if (reg->idx[0].rel_addr)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX,
                "Non-NULL relative address for a MISCTYPE register.");

    if (reg->idx[0].offset >= 2)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX,
                "Invalid offset for a MISCTYPE register.");
}

static void vsir_validate_label_register(struct validation_context *ctx, const struct vsir_operand *reg)
{
    if (reg->precision != VKD3D_SHADER_REGISTER_PRECISION_DEFAULT)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_PRECISION,
                "Invalid precision %#x for a LABEL register.", reg->precision);

    if (reg->data_type != VSIR_DATA_UNUSED)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_DATA_TYPE,
                "Invalid data type \"%s\" (%#x) for a LABEL register.",
                vsir_data_type_get_name(reg->data_type, "<unknown>"), reg->data_type);

    if (reg->dimension != VSIR_DIMENSION_NONE)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_DIMENSION,
                "Invalid dimension %#x for a LABEL register.", reg->dimension);

    if (reg->idx_count != 1)
    {
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX_COUNT,
                "Invalid index count %u for a LABEL register.", reg->idx_count);
        return;
    }

    if (reg->idx[0].rel_addr)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX,
                "Non-NULL relative address for a LABEL register.");

    /* Index == 0 is invalid, but it is temporarily allowed
     * for intermediate stages. Once we support validation
     * dialects we can selectively check for that. */
    if (reg->idx[0].offset > ctx->program->block_count)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX,
                "LABEL register index %u exceeds the maximum count %u.",
                reg->idx[0].offset, ctx->program->block_count);
}

static void vsir_validate_descriptor_indices(struct validation_context *ctx,
        const struct vsir_operand *reg, enum vkd3d_shader_descriptor_type type, const char *name)
{
    const struct vsir_descriptor *descriptor;

    if (!ctx->program->normalisation_flags.has_descriptor_info)
        return;

    if (!(descriptor = vkd3d_shader_find_descriptor(&ctx->program->descriptors, type, reg->idx[0].offset)))
    {
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX,
                "No matching descriptor found for register %s%u.", name, reg->idx[0].offset);
        return;
    }

    if (!reg->idx[1].rel_addr && (reg->idx[1].offset < descriptor->register_index
            || reg->idx[1].offset - descriptor->register_index >= descriptor->count))
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX,
                "Register index %u doesn't belong to the range [%u, %u] for register %s%u.",
                reg->idx[1].offset, descriptor->register_index,
                descriptor->register_index + descriptor->count - 1, name, reg->idx[0].offset);
}

static void vsir_validate_constbuffer_register(struct validation_context *ctx, const struct vsir_operand *reg)
{
    if (reg->dimension != VSIR_DIMENSION_VEC4)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_DIMENSION,
                "Invalid dimension %#x for a CONSTBUFFER register.", reg->dimension);

    if (reg->idx_count != 3)
    {
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX_COUNT,
                "Invalid index count %u for a CONSTBUFFER register.", reg->idx_count);
        return;
    }

    vsir_validate_descriptor_indices(ctx, reg, VKD3D_SHADER_DESCRIPTOR_TYPE_CBV, "cb");
}

static void vsir_validate_sampler_register(struct validation_context *ctx, const struct vsir_operand *reg)
{
    if (reg->precision != VKD3D_SHADER_REGISTER_PRECISION_DEFAULT)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_PRECISION,
                "Invalid precision %#x for a SAMPLER register.", reg->precision);

    if (reg->data_type != VSIR_DATA_UNUSED)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_DATA_TYPE,
                "Invalid data type \"%s\" (%#x) for a SAMPLER register.",
                vsir_data_type_get_name(reg->data_type, "<unknown>"), reg->data_type);

    /* VEC4 is allowed in gather operations. */
    if (reg->dimension == VSIR_DIMENSION_SCALAR)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_DIMENSION,
                "Invalid dimension SCALAR for a SAMPLER register.");

    if (reg->idx_count != 2)
    {
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX_COUNT,
                "Invalid index count %u for a SAMPLER register.", reg->idx_count);
        return;
    }

    vsir_validate_descriptor_indices(ctx, reg, VKD3D_SHADER_DESCRIPTOR_TYPE_SAMPLER, "s");
}

static void vsir_validate_resource_register(struct validation_context *ctx, const struct vsir_operand *reg)
{
    if (reg->precision != VKD3D_SHADER_REGISTER_PRECISION_DEFAULT)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_PRECISION,
                "Invalid precision %#x for a RESOURCE register.", reg->precision);

    if (reg->data_type != VSIR_DATA_UNUSED)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_DATA_TYPE,
                "Invalid data type \"%s\" (%#x) for a RESOURCE register.",
                vsir_data_type_get_name(reg->data_type, "<unknown>"), reg->data_type);

    if (reg->dimension != VSIR_DIMENSION_VEC4)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_DIMENSION,
                "Invalid dimension %#x for a RESOURCE register.", reg->dimension);

    if (reg->idx_count != 2)
    {
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX_COUNT,
                "Invalid index count %u for a RESOURCE register.", reg->idx_count);
        return;
    }

    vsir_validate_descriptor_indices(ctx, reg, VKD3D_SHADER_DESCRIPTOR_TYPE_SRV, "t");
}

static void vsir_validate_uav_register(struct validation_context *ctx, const struct vsir_operand *reg)
{
    if (reg->precision != VKD3D_SHADER_REGISTER_PRECISION_DEFAULT)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_PRECISION,
                "Invalid precision %#x for a UAV register.",
                reg->precision);

    if (reg->data_type != VSIR_DATA_UNUSED)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_DATA_TYPE,
                "Invalid data type \"%s\" (%#x) for a UAV register.",
                vsir_data_type_get_name(reg->data_type, "<unknown>"), reg->data_type);

    /* NONE is allowed in counter operations. */
    if (reg->dimension == VSIR_DIMENSION_SCALAR)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_DIMENSION,
                "Invalid dimension %#x for a UAV register.",
                reg->dimension);

    if (reg->idx_count != 2)
    {
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX_COUNT,
                "Invalid index count %u for a UAV register.",
                reg->idx_count);
        return;
    }

    vsir_validate_descriptor_indices(ctx, reg, VKD3D_SHADER_DESCRIPTOR_TYPE_UAV, "u");
}

static void vsir_validate_ssa_register(struct validation_context *ctx, const struct vsir_operand *reg)
{
    struct validation_context_ssa_data *data;

    if (reg->idx_count != 1)
    {
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX_COUNT,
                "Invalid index count %u for a SSA register.",
                reg->idx_count);
        return;
    }

    if (reg->idx[0].rel_addr)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX,
                "Non-NULL relative address for a SSA register.");

    if (reg->idx[0].offset >= ctx->program->ssa_count)
    {
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX,
                "SSA register index %u exceeds the maximum count %u.",
                reg->idx[0].offset, ctx->program->ssa_count);
        return;
    }

    data = &ctx->ssas[reg->idx[0].offset];

    if (reg->dimension == VSIR_DIMENSION_NONE)
    {
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_DIMENSION,
                "Invalid dimension NONE for a SSA register.");
        return;
    }

    /* SSA registers can be scalar or vec4, provided that each
     * individual register always appears with the same
     * dimension. */
    if (data->dimension == VSIR_DIMENSION_NONE)
    {
        data->dimension = reg->dimension;
        data->data_type = reg->data_type;
        data->first_seen = ctx->instruction_idx;
    }
    else
    {
        if (data->dimension != reg->dimension)
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_DIMENSION,
                    "Invalid dimension %#x for a SSA register: "
                    "it has already been seen with dimension %#x at instruction %zu.",
                    reg->dimension, data->dimension, data->first_seen);

        if (data_type_is_64_bit(data->data_type) != data_type_is_64_bit(reg->data_type))
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_DATA_TYPE,
                    "Invalid data type \"%s\" (%#x) for SSA register %u: "
                    "it has already been seen with data type \"%s\" (%#x) at instruction %zu.",
                    vsir_data_type_get_name(reg->data_type, "<unknown>"), reg->data_type, reg->idx[0].offset,
                    vsir_data_type_get_name(data->data_type, "<unknown>"), data->data_type, data->first_seen);
    }
}

static void vsir_validate_src_operand(struct validation_context *ctx, const struct vsir_src_operand *src);

static bool vsir_rel_addr_reg_type_is_valid(enum vsir_register_type type)
{
    switch (type)
    {
        case VSIR_REGISTER_TEMP:
        case VSIR_REGISTER_SSA:
        case VSIR_REGISTER_ADDR:
        case VSIR_REGISTER_LOOP:
        case VSIR_REGISTER_OUTPOINTID:
            return true;

        default:
            return false;
    }
}

static void vsir_validate_register(struct validation_context *ctx, const struct vsir_operand *reg)
{
    static const struct register_validation_data
    {
        bool valid;
        unsigned int idx_count;
        enum vsir_dimension dimension;
    }
    register_validation_data[] =
    {
        [VSIR_REGISTER_DEPTHOUT]         = {true, 0, VSIR_DIMENSION_SCALAR},
        [VSIR_REGISTER_PRIMID]           = {true, 0, VSIR_DIMENSION_SCALAR},
        [VSIR_REGISTER_OUTPOINTID]       = {true, 0, VSIR_DIMENSION_SCALAR},
        [VSIR_REGISTER_THREADID]         = {true, 0, VSIR_DIMENSION_VEC4},
        [VSIR_REGISTER_THREADGROUPID]    = {true, 0, VSIR_DIMENSION_VEC4},
        [VSIR_REGISTER_LOCALTHREADID]    = {true, 0, VSIR_DIMENSION_VEC4},
        [VSIR_REGISTER_LOCALTHREADINDEX] = {true, 0, VSIR_DIMENSION_VEC4},
        [VSIR_REGISTER_COVERAGE]         = {true, 0, VSIR_DIMENSION_VEC4},
        [VSIR_REGISTER_SAMPLEMASK]       = {true, 0, VSIR_DIMENSION_SCALAR},
        [VSIR_REGISTER_GSINSTID]         = {true, 0, VSIR_DIMENSION_VEC4},
        [VSIR_REGISTER_DEPTHOUTGE]       = {true, 0, VSIR_DIMENSION_SCALAR},
        [VSIR_REGISTER_DEPTHOUTLE]       = {true, 0, VSIR_DIMENSION_SCALAR},
        [VSIR_REGISTER_OUTSTENCILREF]    = {true, 0, VSIR_DIMENSION_SCALAR},
    };

    const struct register_validation_data *validation_data;
    unsigned int i;

    if (reg->type >= VSIR_REGISTER_TYPE_COUNT)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_REGISTER_TYPE, "Invalid register type %#x.",
                reg->type);

    if (reg->precision >= VKD3D_SHADER_REGISTER_PRECISION_COUNT)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_PRECISION, "Invalid register precision %#x.",
                reg->precision);

    if (reg->data_type >= VSIR_DATA_TYPE_COUNT)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_DATA_TYPE, "Invalid register data type %#x.",
                reg->data_type);

    if (reg->dimension >= VSIR_DIMENSION_COUNT)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_DIMENSION, "Invalid register dimension %#x.",
                reg->dimension);

    if (reg->idx_count > ARRAY_SIZE(reg->idx))
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX_COUNT, "Invalid register index count %u.",
                reg->idx_count);

    for (i = 0; i < min(reg->idx_count, ARRAY_SIZE(reg->idx)); ++i)
    {
        const struct vsir_src_operand *src;

        if ((src = reg->idx[i].rel_addr))
        {
            vsir_validate_src_operand(ctx, src);

            if (!vsir_rel_addr_reg_type_is_valid(src->reg.type))
                validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_REGISTER_TYPE,
                        "Invalid register type %#x for a relative address parameter.",
                        src->reg.type);
        }
    }

    switch (reg->type)
    {
        case VSIR_REGISTER_TEMP:
            vsir_validate_temp_register(ctx, reg);
            break;

        case VSIR_REGISTER_INPUT:
            vsir_validate_io_register(ctx, reg);
            break;

        case VSIR_REGISTER_RASTOUT:
            vsir_validate_rastout_register(ctx, reg);
            break;

        case VSIR_REGISTER_OUTPUT:
            vsir_validate_io_register(ctx, reg);
            break;

        case VSIR_REGISTER_MISCTYPE:
            vsir_validate_misctype_register(ctx, reg);
            break;

        case VSIR_REGISTER_LABEL:
            vsir_validate_label_register(ctx, reg);
            break;

        case VSIR_REGISTER_IMMCONST:
            vsir_validate_register_without_indices(ctx, reg);
            break;

        case VSIR_REGISTER_IMMCONST64:
            vsir_validate_register_without_indices(ctx, reg);
            break;

        case VSIR_REGISTER_CONSTBUFFER:
            vsir_validate_constbuffer_register(ctx, reg);
            break;

        case VSIR_REGISTER_NULL:
            vsir_validate_register_without_indices(ctx, reg);
            break;

        case VSIR_REGISTER_SAMPLER:
            vsir_validate_sampler_register(ctx, reg);
            break;

        case VSIR_REGISTER_RESOURCE:
            vsir_validate_resource_register(ctx, reg);
            break;

        case VSIR_REGISTER_UAV:
            vsir_validate_uav_register(ctx, reg);
            break;

        case VSIR_REGISTER_FORKINSTID:
            vsir_validate_register_without_indices(ctx, reg);
            break;

        case VSIR_REGISTER_JOININSTID:
            vsir_validate_register_without_indices(ctx, reg);
            break;

        case VSIR_REGISTER_INCONTROLPOINT:
            vsir_validate_io_register(ctx, reg);
            break;

        case VSIR_REGISTER_OUTCONTROLPOINT:
            vsir_validate_io_register(ctx, reg);
            break;

        case VSIR_REGISTER_PATCHCONST:
            vsir_validate_io_register(ctx, reg);
            break;

        case VSIR_REGISTER_TESSCOORD:
            vsir_validate_register_without_indices(ctx, reg);
            break;

        case VSIR_REGISTER_TEXTURE:
            vsir_validate_texture_register(ctx, reg);
            break;

        case VSIR_REGISTER_SSA:
            vsir_validate_ssa_register(ctx, reg);
            break;

        case VSIR_REGISTER_WAVELANECOUNT:
            vsir_validate_register_without_indices(ctx, reg);
            break;

        case VSIR_REGISTER_WAVELANEINDEX:
            vsir_validate_register_without_indices(ctx, reg);
            break;

        default:
            break;
    }

    if (reg->type >= ARRAY_SIZE(register_validation_data))
        return;

    validation_data = &register_validation_data[reg->type];

    if (!validation_data->valid)
        return;

    if (reg->idx_count != validation_data->idx_count)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX_COUNT,
                "Invalid index count %u for a register of type %#x, expected %u.",
                reg->idx_count, reg->type, validation_data->idx_count);

    if (reg->dimension != validation_data->dimension)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX_COUNT,
                "Invalid dimension %#x for a register of type %#x, expected %#x.",
                reg->dimension, reg->type, validation_data->dimension);
}

static void vsir_validate_io_dst_operand(struct validation_context *ctx, const struct vsir_dst_operand *dst)
{
    struct vsir_io_register_data io_reg_data;
    const struct vsir_signature_element *e;
    unsigned int idx;

    if (!vsir_get_io_register_data(ctx, dst->reg.type, &io_reg_data) || !(io_reg_data.flags & OUTPUT_BIT))
    {
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_REGISTER_TYPE,
                "Invalid register type %#x used as destination parameter.", dst->reg.type);
        return;
    }

    if (ctx->program->normalisation_level >= VSIR_NORMALISED_SM6)
    {
        if (!dst->reg.idx_count)
        {
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_REGISTER_TYPE,
                    "Invalid index count %u for a register of type %#x.",
                    dst->reg.idx_count, dst->reg.type);
            return;
        }

        idx = dst->reg.idx[dst->reg.idx_count - 1].offset;
        e = &io_reg_data.signature->elements[idx];

        if (dst->write_mask & ~e->mask)
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_REGISTER_TYPE,
                    "Invalid destination write mask %#x for signature element with mask %#x.",
                    dst->write_mask, e->mask);
    }
}

static void vsir_validate_dst_operand(struct validation_context *ctx, const struct vsir_dst_operand *dst)
{
    const struct vkd3d_shader_version *version = &ctx->program->shader_version;

    vsir_validate_register(ctx, &dst->reg);

    if (dst->write_mask & ~VKD3DSP_WRITEMASK_ALL)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_WRITE_MASK, "Destination has invalid write mask %#x.",
                dst->write_mask);

    switch (dst->reg.dimension)
    {
        case VSIR_DIMENSION_SCALAR:
            if (dst->write_mask != VKD3DSP_WRITEMASK_0)
                validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_WRITE_MASK, "Scalar destination has invalid write mask %#x.",
                    dst->write_mask);
            break;

        case VSIR_DIMENSION_VEC4:
            if (dst->write_mask == 0)
                validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_WRITE_MASK, "Vec4 destination has empty write mask.");
            break;

        default:
            if (dst->write_mask != 0)
                validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_WRITE_MASK, "Destination of dimension %u has invalid write mask %#x.",
                    dst->reg.dimension, dst->write_mask);
            break;
    }

    if (dst->modifiers & ~VKD3DSPDM_MASK || (ctx->program->normalisation_flags.has_no_modifiers && dst->modifiers))
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_MODIFIERS, "Destination has invalid modifiers %#x.",
                dst->modifiers);

    if (dst->modifiers & VKD3DSPDM_SATURATE)
    {
        switch (dst->reg.data_type)
        {
            case VSIR_DATA_F16:
            case VSIR_DATA_F32:
            case VSIR_DATA_F64:
                break;

            default:
                validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_DATA_TYPE,
                        "Invalid data type \"%s\" (%#x) for destination with saturate modifier.",
                        vsir_data_type_get_name(dst->reg.data_type, "<unknown>"), dst->reg.data_type);
                break;

        }
    }

    switch (dst->shift)
    {
        case 0:
            break;

        case 1:
        case 2:
        case 3:
        case 13:
        case 14:
        case 15:
            if (dst->reg.data_type != VSIR_DATA_F32)
                validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_DATA_TYPE,
                        "Invalid data type \"%s\" (%#x) for destination with shift.",
                        vsir_data_type_get_name(dst->reg.data_type, "<unknown>"), dst->reg.data_type);
            break;

        default:
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SHIFT, "Destination has invalid shift %#x.",
                    dst->shift);
    }

    switch (dst->reg.type)
    {
        case VSIR_REGISTER_SSA:
            if (dst->reg.dimension == VSIR_DIMENSION_VEC4
                    && dst->write_mask != VKD3DSP_WRITEMASK_0
                    && dst->write_mask != (VKD3DSP_WRITEMASK_0 | VKD3DSP_WRITEMASK_1)
                    && dst->write_mask != (VKD3DSP_WRITEMASK_0 | VKD3DSP_WRITEMASK_1 | VKD3DSP_WRITEMASK_2)
                    && dst->write_mask != VKD3DSP_WRITEMASK_ALL)
                validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_WRITE_MASK,
                        "SSA register has invalid write mask %#x.", dst->write_mask);

            if (dst->reg.idx[0].offset < ctx->program->ssa_count)
            {
                struct validation_context_ssa_data *data = &ctx->ssas[dst->reg.idx[0].offset];

                if (data->write_mask == 0)
                {
                    data->write_mask = dst->write_mask;
                    data->first_assigned = ctx->instruction_idx;
                }
                else
                {
                    validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SSA_USAGE,
                            "SSA register is already assigned at instruction %zu.",
                            data->first_assigned);
                }
            }
            break;

        case VSIR_REGISTER_IMMCONST:
        case VSIR_REGISTER_IMMCONST64:
        case VSIR_REGISTER_CONSTBUFFER:
        case VSIR_REGISTER_IMMCONSTBUFFER:
        case VSIR_REGISTER_SAMPLER:
        case VSIR_REGISTER_RESOURCE:
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_REGISTER_TYPE,
                    "Invalid %#x register used as destination parameter.", dst->reg.type);
            break;

        case VSIR_REGISTER_INPUT:
            vsir_validate_io_dst_operand(ctx, dst);
            break;

        case VSIR_REGISTER_OUTPUT:
            vsir_validate_io_dst_operand(ctx, dst);
            break;

        case VSIR_REGISTER_INCONTROLPOINT:
            vsir_validate_io_dst_operand(ctx, dst);
            break;

        case VSIR_REGISTER_OUTCONTROLPOINT:
            vsir_validate_io_dst_operand(ctx, dst);
            break;

        case VSIR_REGISTER_PATCHCONST:
            vsir_validate_io_dst_operand(ctx, dst);
            break;

        case VSIR_REGISTER_TEXTURE:
            if (vkd3d_shader_ver_ge(version, 1, 4))
                validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_REGISTER_TYPE,
                        "Texture registers cannot be written in version %u.%u.", version->major, version->minor);

        default:
            break;
    }
}

static void vsir_validate_io_src_operand(struct validation_context *ctx, const struct vsir_src_operand *src)
{
    struct vsir_io_register_data io_reg_data;

    if (!vsir_get_io_register_data(ctx, src->reg.type, &io_reg_data) || !(io_reg_data.flags & INPUT_BIT))
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_REGISTER_TYPE,
                "Invalid register type %#x used as source parameter.", src->reg.type);
}

#define F64_BIT (1u << VSIR_DATA_F64)
#define F32_BIT (1u << VSIR_DATA_F32)
#define F16_BIT (1u << VSIR_DATA_F16)

#define I32_BIT (1u << VSIR_DATA_I32)

#define U64_BIT (1u << VSIR_DATA_U64)
#define U32_BIT (1u << VSIR_DATA_U32)
#define U16_BIT (1u << VSIR_DATA_U16)

static void vsir_validate_src_operand(struct validation_context *ctx, const struct vsir_src_operand *src)
{
    static const struct
    {
        uint32_t data_type_mask;
    }
    src_modifier_data[VKD3DSPSM_COUNT] =
    {
        [VKD3DSPSM_NEG]     = {F64_BIT | F32_BIT | F16_BIT | I32_BIT | U64_BIT | U32_BIT | U16_BIT},
        [VKD3DSPSM_BIAS]    = {F32_BIT},
        [VKD3DSPSM_BIASNEG] = {F32_BIT},
        [VKD3DSPSM_SIGN]    = {F32_BIT},
        [VKD3DSPSM_SIGNNEG] = {F32_BIT},
        [VKD3DSPSM_COMP]    = {F32_BIT},
        [VKD3DSPSM_X2]      = {F32_BIT},
        [VKD3DSPSM_X2NEG]   = {F32_BIT},
        [VKD3DSPSM_DZ]      = {F32_BIT},
        [VKD3DSPSM_DW]      = {F32_BIT},
        [VKD3DSPSM_ABS]     = {F64_BIT | F32_BIT | F16_BIT},
        [VKD3DSPSM_ABSNEG]  = {F64_BIT | F32_BIT | F16_BIT},
        /* This doesn't make a lot of sense. NOT is used only by D3DBC, and
         * apparently only for IF instructions reading from a CONSTBOOL register.
         * However, currently the D3DBC parser generates those registers of
         * type float, so for the moment let's allow that. */
        [VKD3DSPSM_NOT]     = {F32_BIT},
    };

    vsir_validate_register(ctx, &src->reg);

    if (src->swizzle & ~0x03030303u)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SWIZZLE, "Source has invalid swizzle %#x.",
                src->swizzle);

    if (src->reg.dimension != VSIR_DIMENSION_VEC4 && src->swizzle != 0)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SWIZZLE, "Source of dimension %u has invalid swizzle %#x.",
                src->reg.dimension, src->swizzle);

    if (src->reg.dimension == VSIR_DIMENSION_VEC4 && src->reg.type == VSIR_REGISTER_IMMCONST
            && src->swizzle != VKD3D_SHADER_NO_SWIZZLE)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SWIZZLE,
                "Immediate constant source has invalid swizzle %#x.", src->swizzle);

    if (src->reg.dimension == VSIR_DIMENSION_VEC4 && src->reg.type == VSIR_REGISTER_IMMCONST64
            && src->swizzle != VKD3D_SHADER_SWIZZLE(X, Y, X, X))
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SWIZZLE,
                "Immediate constant source has invalid swizzle %#x.", src->swizzle);

    if (src->modifiers >= VKD3DSPSM_COUNT || (ctx->program->normalisation_flags.has_no_modifiers && src->modifiers))
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_MODIFIERS, "Source has invalid modifiers %#x.",
                src->modifiers);

    if (src->modifiers != VKD3DSPSM_NONE && src->modifiers < ARRAY_SIZE(src_modifier_data))
    {
        if (!(src_modifier_data[src->modifiers].data_type_mask & (1u << src->reg.data_type)))
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_MODIFIERS,
                    "Source has invalid modifier %#x for data type \"%s\" (%#x).",
                    src->modifiers, vsir_data_type_get_name(src->reg.data_type, "<unknown>"), src->reg.data_type);
    }

    switch (src->reg.type)
    {
        case VSIR_REGISTER_SSA:
            if (src->reg.idx[0].offset < ctx->program->ssa_count)
            {
                struct validation_context_ssa_data *data = &ctx->ssas[src->reg.idx[0].offset];
                unsigned int i;

                for (i = 0; i < VKD3D_VEC4_SIZE; ++i)
                    data->read_mask |= (1u << vsir_swizzle_get_component(src->swizzle, i));
            }
            break;

        case VSIR_REGISTER_NULL:
        case VSIR_REGISTER_DEPTHOUT:
        case VSIR_REGISTER_DEPTHOUTGE:
        case VSIR_REGISTER_DEPTHOUTLE:
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_REGISTER_TYPE,
                    "Invalid register of type %#x used as source parameter.", src->reg.type);
            break;

        case VSIR_REGISTER_INPUT:
            vsir_validate_io_src_operand(ctx, src);
            break;

        case VSIR_REGISTER_OUTPUT:
            vsir_validate_io_src_operand(ctx, src);
            break;

        case VSIR_REGISTER_INCONTROLPOINT:
            vsir_validate_io_src_operand(ctx, src);
            break;

        case VSIR_REGISTER_OUTCONTROLPOINT:
            vsir_validate_io_src_operand(ctx, src);
            break;

        case VSIR_REGISTER_PATCHCONST:
            vsir_validate_io_src_operand(ctx, src);
            break;

        default:
            break;
    }
}

static void vsir_validate_dst_count(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction, unsigned int count)
{
    if (instruction->dst_count != count)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_DEST_COUNT,
                "Invalid destination parameter count %zu for instruction \"%s\" (%#x); expected %u.",
                instruction->dst_count, vsir_opcode_get_name(instruction->opcode, "<unknown>"),
                instruction->opcode, count);
}

static void vsir_validate_src_count(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction, unsigned int count)
{
    if (instruction->src_count != count)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SOURCE_COUNT,
                "Invalid source parameter count %zu for instruction \"%s\" (%#x); expected %u.",
                instruction->src_count, vsir_opcode_get_name(instruction->opcode, "<unknown>"),
                instruction->opcode, count);
}

static bool vsir_validate_src_min_count(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction, unsigned int count)
{
    if (instruction->src_count < count)
    {
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SOURCE_COUNT,
                "Invalid source parameter count %zu for instruction \"%s\" (%#x); expected at least %u.",
                instruction->src_count, vsir_opcode_get_name(instruction->opcode, "<unknown>"),
                instruction->opcode, count);
        return false;
    }

    return true;
}

static bool vsir_validate_src_max_count(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction, unsigned int count)
{
    if (instruction->src_count > count)
    {
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SOURCE_COUNT,
                "Invalid source parameter count %zu for instruction \"%s\" (%#x); expected at most %u.",
                instruction->src_count, vsir_opcode_get_name(instruction->opcode, "<unknown>"),
                instruction->opcode, count);
        return false;
    }

    return true;
}

static const char * const signature_type_names[] =
{
    [SIGNATURE_TYPE_INPUT] = "input",
    [SIGNATURE_TYPE_OUTPUT] = "output",
    [SIGNATURE_TYPE_PATCH_CONSTANT] = "patch constant",
};

#define PS_BIT (1u << VKD3D_SHADER_TYPE_PIXEL)
#define VS_BIT (1u << VKD3D_SHADER_TYPE_VERTEX)
#define GS_BIT (1u << VKD3D_SHADER_TYPE_GEOMETRY)
#define HS_BIT (1u << VKD3D_SHADER_TYPE_HULL)
#define DS_BIT (1u << VKD3D_SHADER_TYPE_DOMAIN)
#define CS_BIT (1u << VKD3D_SHADER_TYPE_COMPUTE)

#define FLOAT_BIT (1u << VKD3D_SHADER_COMPONENT_FLOAT)
#define INT_BIT (1u << VKD3D_SHADER_COMPONENT_INT)
#define UINT_BIT (1u << VKD3D_SHADER_COMPONENT_UINT)
#define FLOAT16_BIT (1u << VKD3D_SHADER_COMPONENT_FLOAT16)
#define INT16_BIT (1u << VKD3D_SHADER_COMPONENT_INT16)
#define UINT16_BIT (1u << VKD3D_SHADER_COMPONENT_UINT16)

static const struct sysval_validation_data_element
{
    unsigned int input;
    unsigned int output;
    unsigned int patch_constant;
    unsigned int data_mask;
    unsigned int component_count;
}
sysval_validation_data[] =
{
    [VKD3D_SHADER_SV_POSITION] = {PS_BIT | GS_BIT | HS_BIT | DS_BIT,
            VS_BIT | GS_BIT | HS_BIT | DS_BIT, 0, FLOAT_BIT, 4},
    [VKD3D_SHADER_SV_CLIP_DISTANCE] = {PS_BIT | GS_BIT | HS_BIT | DS_BIT,
            PS_BIT | VS_BIT | GS_BIT | HS_BIT | DS_BIT, 0, FLOAT_BIT, 4},
    [VKD3D_SHADER_SV_CULL_DISTANCE] = {PS_BIT | GS_BIT | HS_BIT | DS_BIT,
            PS_BIT | VS_BIT | GS_BIT | HS_BIT | DS_BIT, 0, FLOAT_BIT, 4},
    [VKD3D_SHADER_SV_RENDER_TARGET_ARRAY_INDEX] = {HS_BIT | DS_BIT | GS_BIT | PS_BIT,
            VS_BIT | HS_BIT | DS_BIT | GS_BIT, 0, UINT_BIT, 1},
    [VKD3D_SHADER_SV_VIEWPORT_ARRAY_INDEX] = {HS_BIT | DS_BIT | GS_BIT | PS_BIT,
            VS_BIT | HS_BIT | DS_BIT | GS_BIT, 0, UINT_BIT, 1},
    [VKD3D_SHADER_SV_VERTEX_ID] = {VS_BIT, 0, 0, UINT_BIT, 1},
    [VKD3D_SHADER_SV_TARGET] = {0, PS_BIT, 0,
            FLOAT_BIT | UINT_BIT | INT_BIT | FLOAT16_BIT | UINT16_BIT | INT16_BIT, 4},
    [VKD3D_SHADER_SV_TESS_FACTOR_QUADEDGE] = {0, 0, HS_BIT | DS_BIT, FLOAT_BIT, 1},
    [VKD3D_SHADER_SV_TESS_FACTOR_QUADINT] = {0, 0, HS_BIT | DS_BIT, FLOAT_BIT, 1},
    [VKD3D_SHADER_SV_TESS_FACTOR_TRIEDGE] = {0, 0, HS_BIT | DS_BIT, FLOAT_BIT, 1},
    [VKD3D_SHADER_SV_TESS_FACTOR_TRIINT] = {0, 0, HS_BIT | DS_BIT, FLOAT_BIT, 1},
    [VKD3D_SHADER_SV_TESS_FACTOR_LINEDET] = {0, 0, HS_BIT | DS_BIT, FLOAT_BIT, 1},
    [VKD3D_SHADER_SV_TESS_FACTOR_LINEDEN] = {0, 0, HS_BIT | DS_BIT, FLOAT_BIT, 1},
};

static void vsir_validate_signature_element(struct validation_context *ctx,
        const struct vsir_signature *signature, struct validation_context_signature_data *signature_data,
        enum vsir_signature_type signature_type, unsigned int idx)
{
    enum vkd3d_tessellator_domain expected_tess_domain = VKD3D_TESSELLATOR_DOMAIN_INVALID;
    bool integer_type = false, is_outer = false, is_gs_output, require_index = true;
    const struct vsir_signature_element *element = &signature->elements[idx];
    const char *signature_type_name = signature_type_names[signature_type];
    unsigned int semantic_index_max = 0, i, j;

    if (element->register_count == 0)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SIGNATURE,
                "element %u of %s signature: Invalid zero register count.", idx, signature_type_name);

    if (ctx->program->normalisation_level < VSIR_NORMALISED_SM6 && element->register_count != 1)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SIGNATURE,
                "element %u of %s signature: Invalid register count %u.", idx, signature_type_name,
                element->register_count);

    if (element->register_index != UINT_MAX && (element->register_index >= MAX_REG_OUTPUT
            || MAX_REG_OUTPUT - element->register_index < element->register_count))
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SIGNATURE,
                "element %u of %s signature: Invalid register index %u and count %u.",
                idx, signature_type_name, element->register_index, element->register_count);

    is_gs_output = ctx->program->shader_version.type == VKD3D_SHADER_TYPE_GEOMETRY
            && signature_type == SIGNATURE_TYPE_OUTPUT;
    if (element->stream_index >= VKD3D_MAX_STREAM_COUNT || (element->stream_index != 0 && !is_gs_output))
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SIGNATURE,
                "element %u of %s signature: Invalid stream index %u.",
                idx, signature_type_name, element->stream_index);

    if (element->mask == 0 || (element->mask & ~0xf))
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SIGNATURE,
                "element %u of %s signature: Invalid mask %#x.", idx, signature_type_name, element->mask);

    if (!vkd3d_bitmask_is_contiguous(element->mask))
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SIGNATURE,
                "element %u of %s signature: Non-contiguous mask %#x.",
                idx, signature_type_name, element->mask);

    if (ctx->program->normalisation_level >= VSIR_NORMALISED_SM4)
    {
        if ((element->used_mask & element->mask) != element->used_mask)
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SIGNATURE,
                    "element %u of %s signature: Invalid usage mask %#x with mask %#x.",
                    idx, signature_type_name, element->used_mask, element->mask);
    }
    else
    {
        if (element->used_mask & ~0xf)
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SIGNATURE,
                    "element %u of %s signature: Invalid usage mask %#x.",
                    idx, signature_type_name, element->used_mask);
    }

    switch (element->sysval_semantic)
    {
        case VKD3D_SHADER_SV_NONE:
        case VKD3D_SHADER_SV_TARGET:
            break;

        case VKD3D_SHADER_SV_POSITION:
        case VKD3D_SHADER_SV_CLIP_DISTANCE:
        case VKD3D_SHADER_SV_CULL_DISTANCE:
        case VKD3D_SHADER_SV_RENDER_TARGET_ARRAY_INDEX:
        case VKD3D_SHADER_SV_VIEWPORT_ARRAY_INDEX:
        case VKD3D_SHADER_SV_VERTEX_ID:
        case VKD3D_SHADER_SV_PRIMITIVE_ID:
        case VKD3D_SHADER_SV_INSTANCE_ID:
        case VKD3D_SHADER_SV_IS_FRONT_FACE:
        case VKD3D_SHADER_SV_SAMPLE_INDEX:
        case VKD3D_SHADER_SV_DEPTH:
        case VKD3D_SHADER_SV_COVERAGE:
        case VKD3D_SHADER_SV_DEPTH_GREATER_EQUAL:
        case VKD3D_SHADER_SV_DEPTH_LESS_EQUAL:
        case VKD3D_SHADER_SV_STENCIL_REF:
            require_index = false;
            break;

        case VKD3D_SHADER_SV_TESS_FACTOR_QUADEDGE:
            expected_tess_domain = VKD3D_TESSELLATOR_DOMAIN_QUAD;
            semantic_index_max = 4;
            is_outer = true;
            break;

        case VKD3D_SHADER_SV_TESS_FACTOR_QUADINT:
            expected_tess_domain = VKD3D_TESSELLATOR_DOMAIN_QUAD;
            semantic_index_max = 2;
            is_outer = false;
            break;

        case VKD3D_SHADER_SV_TESS_FACTOR_TRIEDGE:
            expected_tess_domain = VKD3D_TESSELLATOR_DOMAIN_TRIANGLE;
            semantic_index_max = 3;
            is_outer = true;
            break;

        case VKD3D_SHADER_SV_TESS_FACTOR_TRIINT:
            expected_tess_domain = VKD3D_TESSELLATOR_DOMAIN_TRIANGLE;
            semantic_index_max = 1;
            is_outer = false;
            break;

        case VKD3D_SHADER_SV_TESS_FACTOR_LINEDET:
        case VKD3D_SHADER_SV_TESS_FACTOR_LINEDEN:
            expected_tess_domain = VKD3D_TESSELLATOR_DOMAIN_LINE;
            semantic_index_max = 2;
            is_outer = true;
            break;

        default:
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SIGNATURE,
                    "element %u of %s signature: Invalid system value semantic %#x.",
                    idx, signature_type_name, element->sysval_semantic);
            break;
    }

    if (require_index && element->register_index == UINT_MAX)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SIGNATURE,
                "element %u of %s signature: System value semantic %#x requires a register index.",
                idx, signature_type_name, element->sysval_semantic);

    if (expected_tess_domain != VKD3D_TESSELLATOR_DOMAIN_INVALID)
    {
        if (signature_type != SIGNATURE_TYPE_PATCH_CONSTANT)
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SIGNATURE,
                    "element %u of %s signature: System value semantic %#x is only valid "
                    "in the patch constant signature.",
                    idx, signature_type_name, element->sysval_semantic);

        if (ctx->program->tess_domain != expected_tess_domain)
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SIGNATURE,
                    "element %u of %s signature: Invalid system value semantic %#x for tessellator domain %#x.",
                    idx, signature_type_name, element->sysval_semantic, ctx->program->tess_domain);

        if (element->semantic_index >= semantic_index_max)
        {
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SIGNATURE,
                    "element %u of %s signature: Invalid semantic index %u for system value semantic %#x.",
                    idx, signature_type_name, element->semantic_index, element->sysval_semantic);
        }
        else
        {
            unsigned int *idx_pos = &(is_outer ? ctx->outer_tess_idxs : ctx->inner_tess_idxs)[element->semantic_index];

            if (*idx_pos != ~0u)
                validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SIGNATURE,
                        "element %u of %s signature: Duplicate semantic index %u for system value semantic %#x.",
                        idx, signature_type_name, element->semantic_index, element->sysval_semantic);
            else
                *idx_pos = idx;
        }
    }

    if (element->sysval_semantic < ARRAY_SIZE(sysval_validation_data))
    {
        const struct sysval_validation_data_element *data = &sysval_validation_data[element->sysval_semantic];

        if (data->input || data->output || data->patch_constant)
        {
            unsigned int mask;

            switch (signature_type)
            {
                case SIGNATURE_TYPE_INPUT:
                    mask = data->input;
                    break;

                case SIGNATURE_TYPE_OUTPUT:
                    mask = data->output;
                    break;

                case SIGNATURE_TYPE_PATCH_CONSTANT:
                    mask = data->patch_constant;
                    break;

                default:
                    vkd3d_unreachable();
            }

            if (!(mask & (1u << ctx->program->shader_version.type)))
                validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SIGNATURE,
                        "element %u of %s signature: Invalid system value semantic %#x.",
                        idx, signature_type_name, element->sysval_semantic);
        }

        if (data->component_count != 0)
        {
            if (!((1u << element->component_type) & data->data_mask))
                validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SIGNATURE,
                        "element %u of %s signature: Invalid data type %#x for system value semantic %#x.",
                        idx, signature_type_name, element->component_type, element->sysval_semantic);

            if (vsir_write_mask_component_count(element->mask) > data->component_count)
                validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SIGNATURE,
                        "element %u of %s signature: Invalid mask %#x for system value semantic %#x.",
                        idx, signature_type_name, element->mask, element->sysval_semantic);
        }
    }

    switch (element->component_type)
    {
        case VKD3D_SHADER_COMPONENT_INT:
        case VKD3D_SHADER_COMPONENT_UINT:
        case VKD3D_SHADER_COMPONENT_INT16:
        case VKD3D_SHADER_COMPONENT_UINT16:
            integer_type = true;
            break;

        case VKD3D_SHADER_COMPONENT_FLOAT:
        case VKD3D_SHADER_COMPONENT_FLOAT16:
            break;

        default:
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SIGNATURE,
                    "element %u of %s signature: Invalid component type %#x.",
                    idx, signature_type_name, element->component_type);
            break;
    }

    if (element->min_precision >= VKD3D_SHADER_MINIMUM_PRECISION_COUNT)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SIGNATURE,
                "element %u of %s signature: Invalid minimum precision %#x.",
                idx, signature_type_name, element->min_precision);

    if (element->interpolation_mode >= VKD3DSIM_COUNT)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SIGNATURE,
                "element %u of %s signature: Invalid interpolation mode %#x.",
                idx, signature_type_name, element->interpolation_mode);

    if (integer_type && element->interpolation_mode != VKD3DSIM_NONE
            && element->interpolation_mode != VKD3DSIM_CONSTANT)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SIGNATURE,
                "element %u of %s signature: Invalid interpolation mode %#x for integer component type.",
                idx, signature_type_name, element->interpolation_mode);

    if (element->stream_index >= VKD3D_MAX_STREAM_COUNT || !require_index)
        return;

    for (i = element->register_index; i < MAX_REG_OUTPUT
            && i - element->register_index < element->register_count; ++i)
    {
        struct validation_context_signature_stream_data *stream_data = &signature_data->streams[element->stream_index];
        struct validation_context_signature_register_data *register_data = &stream_data->registers[i];

        for (j = 0; j < VKD3D_VEC4_SIZE; ++j)
        {
            struct validation_context_signature_component_data *component_data = &register_data->components[j];

            if (!(element->mask & (1u << j)))
                continue;

            if (!component_data->element)
                component_data->element = element;
            else
                validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SIGNATURE,
                        "element %u of %s signature: Conflict with element %zu.",
                        idx, signature_type_name, component_data->element - signature->elements);
        }
    }
}

static const unsigned int allowed_signature_phases[] =
{
    [SIGNATURE_TYPE_INPUT]          = PS_BIT | VS_BIT | GS_BIT | HS_BIT | DS_BIT,
    [SIGNATURE_TYPE_OUTPUT]         = PS_BIT | VS_BIT | GS_BIT | HS_BIT | DS_BIT,
    [SIGNATURE_TYPE_PATCH_CONSTANT] = HS_BIT | DS_BIT,
};

static void vsir_validate_signature(struct validation_context *ctx, const struct vsir_signature *signature,
        struct validation_context_signature_data *signature_data, enum vsir_signature_type signature_type)
{
    unsigned int i;

    if (signature->element_count != 0 && !(allowed_signature_phases[signature_type]
            & (1u << ctx->program->shader_version.type)))
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SIGNATURE,
                "Unexpected %s signature.", signature_type_names[signature_type]);

    for (i = 0; i < signature->element_count; ++i)
        vsir_validate_signature_element(ctx, signature, signature_data, signature_type, i);

    if (signature_type == SIGNATURE_TYPE_PATCH_CONSTANT)
    {
        const struct vsir_signature_element *first_element, *element;
        unsigned int expected_outer_count = 0;
        unsigned int expected_inner_count = 0;

        switch (ctx->program->tess_domain)
        {
            case VKD3D_TESSELLATOR_DOMAIN_QUAD:
                expected_outer_count = 4;
                expected_inner_count = 2;
                break;

            case VKD3D_TESSELLATOR_DOMAIN_TRIANGLE:
                expected_outer_count = 3;
                expected_inner_count = 1;
                break;

            case VKD3D_TESSELLATOR_DOMAIN_LINE:
                expected_outer_count = 2;
                expected_inner_count = 0;
                break;

            default:
                break;
        }

        /* After I/O normalisation tessellation factors are merged in a single array. */
        if (ctx->program->normalisation_level >= VSIR_NORMALISED_SM6)
        {
            expected_outer_count = min(1, expected_outer_count);
            expected_inner_count = min(1, expected_inner_count);
        }

        first_element = NULL;
        for (i = 0; i < expected_outer_count; ++i)
        {
            if (ctx->outer_tess_idxs[i] == ~0u)
            {
                validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SIGNATURE,
                        "Missing outer system value semantic %u.", i);
            }
            else
            {
                element = &signature->elements[ctx->outer_tess_idxs[i]];

                if (!first_element)
                {
                    first_element = element;
                    continue;
                }

                if (element->register_index != first_element->register_index + i)
                {
                    validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX,
                            "Invalid register index %u for outer system value semantic %u, expected %u.",
                            element->register_index, i, first_element->register_index + i);
                }

                if (element->mask != first_element->mask)
                {
                    validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_WRITE_MASK,
                            "Invalid mask %#x for outer system value semantic %u, expected %#x.",
                            element->mask, i, first_element->mask);
                }
            }
        }

        first_element = NULL;
        for (i = 0; i < expected_inner_count; ++i)
        {
            if (ctx->inner_tess_idxs[i] == ~0u)
            {
                validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SIGNATURE,
                        "Missing inner system value semantic %u.", i);
            }
            else
            {
                element = &signature->elements[ctx->inner_tess_idxs[i]];

                if (!first_element)
                {
                    first_element = element;
                    continue;
                }

                if (element->register_index != first_element->register_index + i)
                {
                    validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX,
                            "Invalid register index %u for inner system value semantic %u, expected %u.",
                            element->register_index, i, first_element->register_index + i);
                }

                if (element->mask != first_element->mask)
                {
                    validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_WRITE_MASK,
                            "Invalid mask %#x for inner system value semantic %u, expected %#x.",
                            element->mask, i, first_element->mask);
                }
            }
        }
    }
}

static void vsir_validate_descriptors(struct validation_context *ctx)
{
    const struct vsir_descriptor_info *descriptors = &ctx->program->descriptors;
    enum vsir_data_type data_type;
    unsigned int i;

    for (i = 0; i < descriptors->count; ++i)
    {
        const struct vsir_descriptor *descriptor = &descriptors->descriptors[i];
        uint32_t flags_mask = 0, uav_flags_mask = 0;

        if (descriptor->type >= VKD3D_SHADER_DESCRIPTOR_TYPE_COUNT)
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_DESCRIPTOR_TYPE,
                    "Descriptor %u has invalid type %#x.", i, descriptor->type);

        if (descriptor->resource_type >= VKD3D_SHADER_RESOURCE_TYPE_COUNT)
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_RESOURCE_TYPE,
                    "Descriptor %u has invalid resource type %#x.", i, descriptor->resource_type);
        else if ((descriptor->resource_type == VKD3D_SHADER_RESOURCE_NONE)
                != (descriptor->type == VKD3D_SHADER_DESCRIPTOR_TYPE_SAMPLER))
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_RESOURCE_TYPE,
                    "Descriptor %u has invalid resource type %#x for descriptor type %#x.",
                    i, descriptor->resource_type, descriptor->type);

        data_type = descriptor->resource_data_type;
        if (data_type >= VSIR_DATA_TYPE_COUNT)
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_DATA_TYPE,
                    "Descriptor %u has invalid resource data type %#x.", i, data_type);
        else if ((data_type == VSIR_DATA_UNUSED) != (descriptor->type == VKD3D_SHADER_DESCRIPTOR_TYPE_SAMPLER))
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_DATA_TYPE,
                    "Descriptor %u has invalid resource data type %#x for descriptor type %#x.",
                    i, data_type, descriptor->type);
        else if ((descriptor->flags & VKD3D_SHADER_DESCRIPTOR_INFO_FLAG_RAW_BUFFER) && data_type != VSIR_DATA_U32)
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_DATA_TYPE,
                    "Descriptor %u is a raw buffer descriptor but has resource data type \"%s\" (%#x).",
                    i, vsir_data_type_get_name(data_type, "<unknown>"), data_type);
        else if (descriptor->structure_stride && data_type != VSIR_DATA_U32)
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_DATA_TYPE,
                    "Descriptor %u is a structured resource descriptor but has resource data type \"%s\" (%#x).",
                    i, vsir_data_type_get_name(data_type, "<unknown>"), data_type);

        if (!descriptor->count || (descriptor->count > UINT_MAX - descriptor->register_index
                && descriptor->count != UINT_MAX))
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_DESCRIPTOR_COUNT,
                    "Descriptor %u has invalid descriptor count %u starting at index %u.",
                    i, descriptor->count, descriptor->register_index);

        switch (descriptor->type)
        {
            case VKD3D_SHADER_DESCRIPTOR_TYPE_SRV:
                flags_mask = VKD3D_SHADER_DESCRIPTOR_INFO_FLAG_RAW_BUFFER;
                break;

            case VKD3D_SHADER_DESCRIPTOR_TYPE_UAV:
                flags_mask = VKD3D_SHADER_DESCRIPTOR_INFO_FLAG_UAV_COUNTER
                        | VKD3D_SHADER_DESCRIPTOR_INFO_FLAG_UAV_READ
                        | VKD3D_SHADER_DESCRIPTOR_INFO_FLAG_UAV_ATOMICS
                        | VKD3D_SHADER_DESCRIPTOR_INFO_FLAG_RAW_BUFFER;
                uav_flags_mask = VKD3DSUF_GLOBALLY_COHERENT
                        | VKD3DSUF_RASTERISER_ORDERED_VIEW
                        | VKD3DSUF_ORDER_PRESERVING_COUNTER;
                break;

            case VKD3D_SHADER_DESCRIPTOR_TYPE_CBV:
                break;

            case VKD3D_SHADER_DESCRIPTOR_TYPE_SAMPLER:
                flags_mask = VKD3D_SHADER_DESCRIPTOR_INFO_FLAG_SAMPLER_COMPARISON_MODE;
                break;

            case VKD3D_SHADER_DESCRIPTOR_TYPE_FORCE_32BIT:
                break;
        }

        if (descriptor->flags & ~flags_mask)
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_FLAGS,
                    "Descriptor %u of type %#x has invalid flags %#x.",
                    i, descriptor->type, descriptor->flags);

        if (descriptor->uav_flags & ~uav_flags_mask)
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_FLAGS,
                    "Descriptor %u of type %#x has invalid UAV flags %#x.",
                    i, descriptor->type, descriptor->uav_flags);
    }
}

static const char *name_from_cf_type(enum vsir_control_flow_type type)
{
    switch (type)
    {
        case VSIR_CF_STRUCTURED:
            return "structured";
        case VSIR_CF_BLOCKS:
            return "block-based";
        default:
            vkd3d_unreachable();
    }
}

static void vsir_validate_cf_type(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction, enum vsir_control_flow_type expected_type)
{
    if (ctx->program->cf_type != expected_type)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_CONTROL_FLOW,
                "Invalid instruction \"%s\" (%#x) in %s shader.",
                vsir_opcode_get_name(instruction->opcode, "<unknown>"),
                instruction->opcode, name_from_cf_type(ctx->program->cf_type));
}

static void vsir_validator_push_block(struct validation_context *ctx, enum vkd3d_shader_opcode opcode)
{
    if (!vkd3d_array_reserve((void **)&ctx->blocks, &ctx->blocks_capacity, ctx->depth + 1, sizeof(*ctx->blocks)))
    {
        ctx->status = VKD3D_ERROR_OUT_OF_MEMORY;
        return;
    }
    ctx->blocks[ctx->depth++] = opcode;
}

static void vsir_validate_hull_shader_phase(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction)
{
    if (ctx->program->shader_version.type != VKD3D_SHADER_TYPE_HULL)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_OPCODE,
                "Phase instruction \"%s\" (%#x) is only valid in a hull shader.",
                vsir_opcode_get_name(instruction->opcode, "<unknown>"), instruction->opcode);
    if (ctx->depth != 0)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_CONTROL_FLOW,
                "Phase instruction \"%s\" (%#x) must appear at the top level.",
                vsir_opcode_get_name(instruction->opcode, "<unknown>"), instruction->opcode);
    ctx->phase = instruction->opcode;
    ctx->dcl_temps_found = false;
}

static void vsir_validate_elementwise_operation(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction, const bool types[VSIR_DATA_TYPE_COUNT])
{
    enum vsir_data_type dst_data_type, src_data_type;
    unsigned int i;

    if (instruction->dst_count < 1)
        return;

    dst_data_type = instruction->dst[0].reg.data_type;

    if (dst_data_type >= VSIR_DATA_TYPE_COUNT)
        return;

    if (!types[dst_data_type])
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_DATA_TYPE,
                "Invalid data type \"%s\" (%#x) for elementwise operation \"%s\" (%#x).",
                vsir_data_type_get_name(dst_data_type, "<unknown>"), dst_data_type,
                vsir_opcode_get_name(instruction->opcode, "<unknown>"), instruction->opcode);

    for (i = 0; i < instruction->src_count; ++i)
    {
        if ((src_data_type = instruction->src[i].reg.data_type) != dst_data_type)
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_DATA_TYPE,
                    "Data type \"%s\" (%#x) for operand %u doesn't match the destination data type \"%s\" (%#x) "
                    "for elementwise operation \"%s\" (%#x).",
                    vsir_data_type_get_name(src_data_type, "<unknown>"), src_data_type, i,
                    vsir_data_type_get_name(dst_data_type, "<unknown>"), dst_data_type,
                    vsir_opcode_get_name(instruction->opcode, "<unknown>"), instruction->opcode);
    }
}

static void vsir_validate_double_elementwise_operation(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction)
{
    static const bool types[VSIR_DATA_TYPE_COUNT] =
    {
        [VSIR_DATA_F64] = true,
    };

    vsir_validate_elementwise_operation(ctx, instruction, types);
}

static void vsir_validate_float_elementwise_operation(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction)
{
    static const bool types[VSIR_DATA_TYPE_COUNT] =
    {
        [VSIR_DATA_F32] = true,
    };

    vsir_validate_elementwise_operation(ctx, instruction, types);
}

static void vsir_validate_float_or_double_elementwise_operation(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction)
{
    static const bool types[VSIR_DATA_TYPE_COUNT] =
    {
        [VSIR_DATA_F32] = true,
        [VSIR_DATA_F64] = true,
    };

    vsir_validate_elementwise_operation(ctx, instruction, types);
}

static void vsir_validate_integer_elementwise_operation(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction)
{
    static const bool types[VSIR_DATA_TYPE_COUNT] =
    {
        [VSIR_DATA_I32] = true,
        [VSIR_DATA_I64] = true,
        [VSIR_DATA_U32] = true,
        [VSIR_DATA_U64] = true,
    };

    vsir_validate_elementwise_operation(ctx, instruction, types);
}

static void vsir_validate_signed_integer_elementwise_operation(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction)
{
    static const bool types[VSIR_DATA_TYPE_COUNT] =
    {
        [VSIR_DATA_I32] = true,
        [VSIR_DATA_I64] = true,
    };

    vsir_validate_elementwise_operation(ctx, instruction, types);
}

static void vsir_validate_logic_elementwise_operation(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction)
{
    static const bool types[VSIR_DATA_TYPE_COUNT] =
    {
        [VSIR_DATA_BOOL] = true,
        [VSIR_DATA_I32] = true,
        [VSIR_DATA_U32] = true,
        [VSIR_DATA_U64] = true,
    };

    vsir_validate_elementwise_operation(ctx, instruction, types);
}

static void vsir_validate_comparison_operation(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction, const bool types[VSIR_DATA_TYPE_COUNT])
{
    enum vsir_data_type dst_data_type, src_data_type, data_type;
    unsigned int i;

    if (instruction->dst_count < 1)
        return;

    dst_data_type = instruction->dst[0].reg.data_type;

    if (dst_data_type != VSIR_DATA_U32 && dst_data_type != VSIR_DATA_BOOL)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_DATA_TYPE,
                "Invalid data type \"%s\" (%#x) for result of comparison operation \"%s\" (%#x).",
                vsir_data_type_get_name(dst_data_type, "<unknown>"), dst_data_type,
                vsir_opcode_get_name(instruction->opcode, "<unknown>"), instruction->opcode);

    if (instruction->src_count == 0)
        return;

    src_data_type = instruction->src[0].reg.data_type;

    if (src_data_type >= VSIR_DATA_TYPE_COUNT)
        return;

    if (!types[src_data_type])
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_DATA_TYPE,
                "Invalid data type \"%s\" (%#x) for comparison operation \"%s\" (%#x).",
                vsir_data_type_get_name(src_data_type, "<unknown>"), src_data_type,
                vsir_opcode_get_name(instruction->opcode, "<unknown>"), instruction->opcode);

    for (i = 1; i < instruction->src_count; ++i)
    {
        if ((data_type = instruction->src[i].reg.data_type) != src_data_type)
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_DATA_TYPE,
                    "Data type \"%s\" (%#x) for operand %u doesn't match the first "
                    "operands data type \"%s\" (%#x) for comparison operation \"%s\" (%#x).",
                    vsir_data_type_get_name(data_type, "<unknown>"), data_type, i,
                    vsir_data_type_get_name(src_data_type, "<unknown>"), src_data_type,
                    vsir_opcode_get_name(instruction->opcode, "<unknown>"), instruction->opcode);
    }
}

static void vsir_validate_double_comparison_operation(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction)
{
    static const bool types[VSIR_DATA_TYPE_COUNT] =
    {
        [VSIR_DATA_F64] = true,
    };

    vsir_validate_comparison_operation(ctx, instruction, types);
}

static void vsir_validate_float_comparison_operation(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction)
{
    static const bool types[VSIR_DATA_TYPE_COUNT] =
    {
        [VSIR_DATA_F32] = true,
        [VSIR_DATA_F64] = true,
    };

    vsir_validate_comparison_operation(ctx, instruction, types);
}

static void vsir_validate_integer_comparison_operation(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction)
{
    static const bool types[VSIR_DATA_TYPE_COUNT] =
    {
        [VSIR_DATA_I32] = true,
        [VSIR_DATA_U32] = true,
        [VSIR_DATA_U64] = true,
    };

    vsir_validate_comparison_operation(ctx, instruction, types);
}

static void vsir_validate_signed_integer_comparison_operation(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction)
{
    static const bool types[VSIR_DATA_TYPE_COUNT] =
    {
        [VSIR_DATA_I32] = true,
        [VSIR_DATA_I64] = true,
    };

    vsir_validate_comparison_operation(ctx, instruction, types);
}

static void vsir_validate_cast_operation(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction,
        const bool src_types[VSIR_DATA_TYPE_COUNT], const bool dst_types[VSIR_DATA_TYPE_COUNT])
{
    enum vsir_data_type dst_data_type, src_data_type;

    if (instruction->dst_count < 1 || instruction->src_count < 1)
        return;

    dst_data_type = instruction->dst[0].reg.data_type;
    src_data_type = instruction->src[0].reg.data_type;

    if (src_data_type >= VSIR_DATA_TYPE_COUNT || dst_data_type >= VSIR_DATA_TYPE_COUNT)
        return;

    if (!src_types[src_data_type])
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_DATA_TYPE,
                "Invalid source data type \"%s\" (%#x) for cast operation \"%s\" (%#x).",
                vsir_data_type_get_name(src_data_type, "<unknown>"), src_data_type,
                vsir_opcode_get_name(instruction->opcode, "<unknown>"), instruction->opcode);

    if (!dst_types[dst_data_type])
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_DATA_TYPE,
                "Invalid destination data type \"%s\" (%#x) for cast operation \"%s\" (%#x).",
                vsir_data_type_get_name(dst_data_type, "<unknown>"), dst_data_type,
                vsir_opcode_get_name(instruction->opcode, "<unknown>"), instruction->opcode);
}

static void vsir_validate_shift_operation(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction, const bool types[VSIR_DATA_TYPE_COUNT])
{
    enum vsir_data_type dst_data_type, src_data_type;

    static const bool shift_types[] =
    {
        [VSIR_DATA_I32] = true,
        [VSIR_DATA_I64] = true,
        [VSIR_DATA_U32] = true,
        [VSIR_DATA_U64] = true,
    };

    dst_data_type = instruction->dst[0].reg.data_type;
    if ((size_t)dst_data_type >= VSIR_DATA_TYPE_COUNT || !types[dst_data_type])
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_DATA_TYPE,
                "Invalid destination data type \"%s\" (%#x) for shift operation \"%s\" (%#x).",
                vsir_data_type_get_name(dst_data_type, "<unknown>"), dst_data_type,
                vsir_opcode_get_name(instruction->opcode, "<unknown>"), instruction->opcode);

    if ((src_data_type = instruction->src[0].reg.data_type) != dst_data_type)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_DATA_TYPE,
                "Data type \"%s\" (%#x) for source operand 0 doesn't match destination data type \"%s\" (%#x) "
                "for shift operation \"%s\" (%#x).",
                vsir_data_type_get_name(src_data_type, "<unknown>"), src_data_type,
                vsir_data_type_get_name(dst_data_type, "<unknown>"), dst_data_type,
                vsir_opcode_get_name(instruction->opcode, "<unknown>"), instruction->opcode);

    src_data_type = instruction->src[1].reg.data_type;
    if ((size_t)src_data_type >= ARRAY_SIZE(shift_types) || !shift_types[src_data_type])
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_DATA_TYPE,
                "Invalid source operand 1 data type \"%s\" (%#x) for shift operation \"%s\" (%#x).",
                vsir_data_type_get_name(src_data_type, "<unknown>"), src_data_type,
                vsir_opcode_get_name(instruction->opcode, "<unknown>"), instruction->opcode);
}

static void vsir_validate_bem(struct validation_context *ctx, const struct vkd3d_shader_instruction *instruction)
{
    const struct vkd3d_shader_version *version = &ctx->program->shader_version;

    if (version->type != VKD3D_SHADER_TYPE_PIXEL)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_REGISTER_TYPE,
                "BEM cannot be used in shader type %#x.", version->type);

    if (version->major != 1 || version->minor != 4)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_OPCODE,
                "BEM cannot be used in version %u.%u.", version->major, version->minor);

    if (instruction->dst[0].write_mask != 0x3)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_WRITE_MASK,
                "Invalid BEM write mask %#x.", instruction->dst[0].write_mask);

    /* Strictly not an elementwise operation, but we expect all the arguments
     * to be float. */
    vsir_validate_float_elementwise_operation(ctx, instruction);
}

static void vsir_validate_branch(struct validation_context *ctx, const struct vkd3d_shader_instruction *instruction)
{
    size_t i;

    vsir_validate_cf_type(ctx, instruction, VSIR_CF_BLOCKS);
    vsir_validate_dst_count(ctx, instruction, 0);

    if (!vsir_validate_src_min_count(ctx, instruction, 1))
        return;

    if (vsir_operand_is_label(&instruction->src[0].reg))
    {
        /* Unconditional branch: parameters are jump label,
         * optional merge label, optional continue label. */
        vsir_validate_src_max_count(ctx, instruction, 3);

        for (i = 0; i < instruction->src_count; ++i)
        {
            if (!vsir_operand_is_label(&instruction->src[i].reg))
                validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_REGISTER_TYPE,
                        "Invalid register of type %#x in unconditional BRANCH instruction, expected LABEL.",
                        instruction->src[i].reg.type);
        }
    }
    else
    {
        /* Conditional branch: parameters are condition, true
         * jump label, false jump label, optional merge label,
         * optional continue label. */
        vsir_validate_src_min_count(ctx, instruction, 3);
        vsir_validate_src_max_count(ctx, instruction, 5);

        for (i = 1; i < instruction->src_count; ++i)
        {
            if (!vsir_operand_is_label(&instruction->src[i].reg))
                validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_REGISTER_TYPE,
                        "Invalid register of type %#x in conditional BRANCH instruction, expected LABEL.",
                        instruction->src[i].reg.type);
        }
    }

    ctx->inside_block = false;
}

static void vsir_validate_dcl_gs_instances(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction)
{
    if (!instruction->declaration.count || instruction->declaration.count > 32)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_GS, "GS instance count %u is invalid.",
                instruction->declaration.count);
}

static void vsir_validate_dcl_hs_max_tessfactor(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction)
{
    /* Exclude non-finite values. */
    if (!(instruction->declaration.max_tessellation_factor >= 1.0f
            && instruction->declaration.max_tessellation_factor <= 64.0f))
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_TESSELLATION,
                "Max tessellation factor %f is invalid.",
                instruction->declaration.max_tessellation_factor);
}

static void vsir_validate_dcl_index_range(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction)
{
    unsigned int i, j, base_register_idx, effective_write_mask = 0, control_point_count, first_component = UINT_MAX;
    const struct vkd3d_shader_index_range *range = &instruction->declaration.index_range;
    enum vkd3d_shader_sysval_semantic sysval = ~0u;
    struct vsir_io_register_data io_reg_data;
    const struct vsir_signature *signature;
    bool has_control_point;

    if (ctx->program->normalisation_level >= VSIR_NORMALISED_SM6)
    {
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_OPCODE,
                "DCL_INDEX_RANGE is not allowed with fully normalised input/output.");
        return;
    }

    if (range->dst.modifiers != VKD3DSPDM_NONE)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_MODIFIERS,
                "Invalid modifier %#x on a DCL_INDEX_RANGE destination parameter.", range->dst.modifiers);

    if (range->dst.shift != 0)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SHIFT,
                "Invalid shift %u on a DCL_INDEX_RANGE destination parameter.", range->dst.shift);

    if (!vsir_get_io_register_data(ctx, range->dst.reg.type, &io_reg_data))
    {
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_REGISTER_TYPE,
                "Invalid register type %#x in DCL_INDEX_RANGE instruction.",
                range->dst.reg.type);
        return;
    }

    signature = io_reg_data.signature;
    has_control_point = io_reg_data.flags & CONTROL_POINT_BIT;
    control_point_count = io_reg_data.control_point_count;

    if (range->dst.reg.idx_count != 1 + !!has_control_point)
    {
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX_COUNT,
                "Invalid index count %u in DCL_INDEX_RANGE instruction.",
                range->dst.reg.idx_count);
        return;
    }

    if (range->dst.reg.idx[0].rel_addr || (has_control_point && range->dst.reg.idx[1].rel_addr))
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX,
                "Invalid relative address in DCL_INDEX_RANGE instruction.");

    if (has_control_point)
    {
        if (range->dst.reg.idx[0].offset != control_point_count)
        {
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX,
                    "Invalid control point index %u in DCL_INDEX_RANGE instruction, expected %u.",
                    range->dst.reg.idx[0].offset, control_point_count);
        }

        base_register_idx = range->dst.reg.idx[1].offset;
    }
    else
    {
        base_register_idx = range->dst.reg.idx[0].offset;
    }

    if (range->register_count < 2)
    {
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_RANGE,
                "Invalid register count %u in DCL_INDEX_RANGE instruction, expected at least 2.",
                range->register_count);
        return;
    }

    /* Check that for each register in the range the write mask intersects at
     * most one (and possibly zero) signature elements. Keep track of the union
     * of all signature element masks. */
    for (i = 0; i < range->register_count; ++i)
    {
        bool found = false;

        for (j = 0; j < signature->element_count; ++j)
        {
            const struct vsir_signature_element *element = &signature->elements[j];

            if (base_register_idx + i != element->register_index || !(range->dst.write_mask & element->mask))
                continue;

            if (found)
                validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_WRITE_MASK,
                        "Invalid write mask %#x on a DCL_INDEX_RANGE destination parameter.",
                        range->dst.write_mask);

            found = true;

            if (first_component == UINT_MAX)
                first_component = vsir_write_mask_get_component_idx(element->mask);
            else if (first_component != vsir_write_mask_get_component_idx(element->mask))
                validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_WRITE_MASK,
                        "Signature masks are not left-aligned within a DCL_INDEX_RANGE.");

            effective_write_mask |= element->mask;
        }
    }

    /* Check again to have at most one intersection for each register, but this
     * time using the effective write mask. Also check that we have stabilized,
     * i.e., the effective write mask now contains all the signature element
     * masks. This important for being able to merge all the signature elements
     * in a single one without conflicts (there is no hard reason why we
     * couldn't support an effective write mask that stabilizes after more
     * iterations, but the code would be more complicated, and we avoid that if
     * we can). */
    for (i = 0; i < range->register_count; ++i)
    {
        bool found = false;

        for (j = 0; j < signature->element_count; ++j)
        {
            const struct vsir_signature_element *element = &signature->elements[j];

            if (base_register_idx + i != element->register_index || !(effective_write_mask & element->mask))
                continue;

            if (element->sysval_semantic != VKD3D_SHADER_SV_NONE
                    && !vsir_sysval_semantic_is_tess_factor(element->sysval_semantic))
                validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SIGNATURE,
                        "Invalid sysval semantic %#x on a signature element touched by DCL_INDEX_RANGE.",
                        element->sysval_semantic);

            if (sysval == ~0u)
            {
                sysval = element->sysval_semantic;
                /* Line density and line detail can be arrayed together. */
                if (sysval == VKD3D_SHADER_SV_TESS_FACTOR_LINEDEN)
                    sysval = VKD3D_SHADER_SV_TESS_FACTOR_LINEDET;
            }
            else
            {
                if (sysval != element->sysval_semantic)
                    validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SIGNATURE,
                            "Inconsistent sysval semantic %#x on a signature element touched by DCL_INDEX_RANGE, "
                            "%#x was already seen.",
                            element->sysval_semantic, sysval);
            }

            if (found)
                validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_WRITE_MASK,
                        "Invalid write mask %#x on a DCL_INDEX_RANGE destination parameter.",
                        range->dst.write_mask);

            found = true;

            if (~effective_write_mask & element->mask)
                validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_WRITE_MASK,
                        "Invalid write mask %#x on a signature element touched by a "
                        "DCL_INDEX_RANGE instruction with effective write mask %#x.",
                        element->mask, effective_write_mask);

            if (first_component != vsir_write_mask_get_component_idx(element->mask))
                validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_WRITE_MASK,
                        "Signature element masks are not left-aligned within a DCL_INDEX_RANGE.");
        }
    }

    VKD3D_ASSERT(sysval != ~0u);
}

static void vsir_validate_dcl_input(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction)
{
    switch (instruction->declaration.dst.reg.type)
    {
        /* Signature input registers. */
        case VSIR_REGISTER_INPUT:
        case VSIR_REGISTER_INCONTROLPOINT:
        case VSIR_REGISTER_OUTCONTROLPOINT:
        case VSIR_REGISTER_PATCHCONST:
        /* Non-signature input registers. */
        case VSIR_REGISTER_PRIMID:
        case VSIR_REGISTER_FORKINSTID:
        case VSIR_REGISTER_JOININSTID:
        case VSIR_REGISTER_THREADID:
        case VSIR_REGISTER_THREADGROUPID:
        case VSIR_REGISTER_LOCALTHREADID:
        case VSIR_REGISTER_LOCALTHREADINDEX:
        case VSIR_REGISTER_COVERAGE:
        case VSIR_REGISTER_TESSCOORD:
        case VSIR_REGISTER_OUTPOINTID:
        case VSIR_REGISTER_GSINSTID:
        case VSIR_REGISTER_WAVELANECOUNT:
        case VSIR_REGISTER_WAVELANEINDEX:
            break;

        default:
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_REGISTER_TYPE,
                    "Invalid register type %#x in instruction DCL_INPUT.",
                    instruction->declaration.dst.reg.type);
    }
}

static void vsir_validate_dcl_input_primitive(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction)
{
    if (instruction->declaration.primitive_type.type == VKD3D_PT_UNDEFINED
            || instruction->declaration.primitive_type.type >= VKD3D_PT_COUNT)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_GS, "GS input primitive %u is invalid.",
                instruction->declaration.primitive_type.type);
}

static void vsir_validate_dcl_input_ps(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction)
{
    switch (instruction->declaration.dst.reg.type)
    {
        case VSIR_REGISTER_INPUT:
            break;

        default:
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_REGISTER_TYPE,
                    "Invalid register type %#x in instruction DCL_INPUT_PS.",
                    instruction->declaration.dst.reg.type);
    }
}

static void vsir_validate_dcl_input_ps_sgv(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction)
{
    switch (instruction->declaration.register_semantic.reg.reg.type)
    {
        case VSIR_REGISTER_INPUT:
            break;

        default:
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_REGISTER_TYPE,
                    "Invalid register type %#x in instruction DCL_INPUT_PS_SGV.",
                    instruction->declaration.register_semantic.reg.reg.type);
    }
}

static void vsir_validate_dcl_input_ps_siv(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction)
{
    switch (instruction->declaration.register_semantic.reg.reg.type)
    {
        case VSIR_REGISTER_INPUT:
            break;

        default:
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_REGISTER_TYPE,
                    "Invalid register type %#x in instruction DCL_INPUT_PS_SIV.",
                    instruction->declaration.register_semantic.reg.reg.type);
    }
}

static void vsir_validate_dcl_input_sgv(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction)
{
    switch (instruction->declaration.register_semantic.reg.reg.type)
    {
        case VSIR_REGISTER_INPUT:
            break;

        default:
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_REGISTER_TYPE,
                    "Invalid register type %#x in instruction DCL_INPUT_SGV.",
                    instruction->declaration.register_semantic.reg.reg.type);
    }
}

static void vsir_validate_dcl_input_siv(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction)
{
    switch (instruction->declaration.register_semantic.reg.reg.type)
    {
        case VSIR_REGISTER_INPUT:
        case VSIR_REGISTER_PATCHCONST:
            break;

        default:
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_REGISTER_TYPE,
                    "Invalid register type %#x in instruction DCL_INPUT_SIV.",
                    instruction->declaration.register_semantic.reg.reg.type);
    }
}

static void vsir_validate_dcl_output(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction)
{
    switch (instruction->declaration.dst.reg.type)
    {
        /* Signature output registers. */
        case VSIR_REGISTER_OUTPUT:
        case VSIR_REGISTER_PATCHCONST:
        /* Non-signature output registers. */
        case VSIR_REGISTER_DEPTHOUT:
        case VSIR_REGISTER_SAMPLEMASK:
        case VSIR_REGISTER_DEPTHOUTGE:
        case VSIR_REGISTER_DEPTHOUTLE:
        case VSIR_REGISTER_OUTSTENCILREF:
            break;

        default:
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_REGISTER_TYPE,
                    "Invalid register type %#x in instruction DCL_OUTPUT.",
                    instruction->declaration.dst.reg.type);
    }
}

static void vsir_validate_dcl_output_control_point_count(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction)
{
    if (!instruction->declaration.count || instruction->declaration.count > 32)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_TESSELLATION,
                "Output control point count %u is invalid.",
                instruction->declaration.count);
}

static void vsir_validate_dcl_output_siv(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction)
{
    switch (instruction->declaration.register_semantic.reg.reg.type)
    {
        case VSIR_REGISTER_OUTPUT:
        case VSIR_REGISTER_PATCHCONST:
            break;

        default:
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_REGISTER_TYPE,
                    "Invalid register type %#x in instruction DCL_OUTPUT_SIV.",
                    instruction->declaration.register_semantic.reg.reg.type);
    }
}

static void vsir_validate_dcl_output_topology(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction)
{
    if (instruction->declaration.primitive_type.type == VKD3D_PT_UNDEFINED
            || instruction->declaration.primitive_type.type >= VKD3D_PT_COUNT)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_GS, "GS output primitive %u is invalid.",
                instruction->declaration.primitive_type.type);
}

static void vsir_validate_dcl_temps(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction)
{
    if (ctx->dcl_temps_found)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_DUPLICATE_DCL_TEMPS,
                "Duplicate DCL_TEMPS instruction.");
    if (instruction->declaration.count > ctx->program->temp_count)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_DCL_TEMPS,
                "Invalid DCL_TEMPS count %u, expected at most %u.",
                instruction->declaration.count, ctx->program->temp_count);
    ctx->dcl_temps_found = true;
}

static void vsir_validate_dcl_tessellator_domain(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction)
{
    if (instruction->declaration.tessellator_domain == VKD3D_TESSELLATOR_DOMAIN_INVALID
            || instruction->declaration.tessellator_domain >= VKD3D_TESSELLATOR_DOMAIN_COUNT)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_TESSELLATION,
                "Tessellator domain %#x is invalid.", instruction->declaration.tessellator_domain);

    if (instruction->declaration.tessellator_domain != ctx->program->tess_domain)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_TESSELLATION,
                "DCL_TESSELLATOR_DOMAIN argument %#x doesn't match the shader tessellator domain %#x.",
                instruction->declaration.tessellator_domain, ctx->program->tess_domain);
}

static void vsir_validate_dcl_tessellator_output_primitive(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction)
{
    if (!instruction->declaration.tessellator_output_primitive
            || instruction->declaration.tessellator_output_primitive
            > VKD3D_SHADER_TESSELLATOR_OUTPUT_TRIANGLE_CCW)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_TESSELLATION,
                "Tessellator output primitive %#x is invalid.",
                instruction->declaration.tessellator_output_primitive);
}

static void vsir_validate_dcl_tessellator_partitioning(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction)
{
    if (!instruction->declaration.tessellator_partitioning
            || instruction->declaration.tessellator_partitioning
            > VKD3D_SHADER_TESSELLATOR_PARTITIONING_FRACTIONAL_EVEN)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_TESSELLATION,
                "Tessellator partitioning %#x is invalid.",
                instruction->declaration.tessellator_partitioning);
}

static void vsir_validate_dcl_vertices_out(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction)
{
    if (instruction->declaration.count > 1024)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_GS, "GS output vertex count %u is invalid.",
                instruction->declaration.count);
}

static void vsir_validate_else(struct validation_context *ctx, const struct vkd3d_shader_instruction *instruction)
{
    vsir_validate_cf_type(ctx, instruction, VSIR_CF_STRUCTURED);
    if (ctx->depth == 0 || ctx->blocks[ctx->depth - 1] != VSIR_OP_IF)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_CONTROL_FLOW,
                "ELSE instruction doesn't terminate IF block.");
    else
        ctx->blocks[ctx->depth - 1] = VSIR_OP_ELSE;
}

static void vsir_validate_endif(struct validation_context *ctx, const struct vkd3d_shader_instruction *instruction)
{
    vsir_validate_cf_type(ctx, instruction, VSIR_CF_STRUCTURED);
    if (ctx->depth == 0 || (ctx->blocks[ctx->depth - 1] != VSIR_OP_IF
            && ctx->blocks[ctx->depth - 1] != VSIR_OP_ELSE))
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_CONTROL_FLOW,
                "ENDIF instruction doesn't terminate IF/ELSE block.");
    else
        --ctx->depth;
}

static void vsir_validate_endloop(struct validation_context *ctx, const struct vkd3d_shader_instruction *instruction)
{
    vsir_validate_cf_type(ctx, instruction, VSIR_CF_STRUCTURED);
    if (ctx->depth == 0 || ctx->blocks[ctx->depth - 1] != VSIR_OP_LOOP)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_CONTROL_FLOW,
                "ENDLOOP instruction doesn't terminate LOOP block.");
    else
        --ctx->depth;
}

static void vsir_validate_endrep(struct validation_context *ctx, const struct vkd3d_shader_instruction *instruction)
{
    vsir_validate_cf_type(ctx, instruction, VSIR_CF_STRUCTURED);
    if (ctx->depth == 0 || ctx->blocks[ctx->depth - 1] != VSIR_OP_REP)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_CONTROL_FLOW,
                "ENDREP instruction doesn't terminate REP block.");
    else
        --ctx->depth;
}

static void vsir_validate_endswitch(struct validation_context *ctx, const struct vkd3d_shader_instruction *instruction)
{
    vsir_validate_cf_type(ctx, instruction, VSIR_CF_STRUCTURED);
    if (ctx->depth == 0 || ctx->blocks[ctx->depth - 1] != VSIR_OP_SWITCH)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_CONTROL_FLOW,
                "ENDSWITCH instruction doesn't terminate SWITCH block.");
    else
        --ctx->depth;
}

static void vsir_validate_ftoi(struct validation_context *ctx, const struct vkd3d_shader_instruction *instruction)
{
    static const bool src_types[VSIR_DATA_TYPE_COUNT] =
    {
        [VSIR_DATA_F16] = true,
        [VSIR_DATA_F32] = true,
        [VSIR_DATA_F64] = true,
    };
    static const bool dst_types[VSIR_DATA_TYPE_COUNT] =
    {
        [VSIR_DATA_I32] = true,
        [VSIR_DATA_U32] = true,
        [VSIR_DATA_I64] = true,
    };

    vsir_validate_cast_operation(ctx, instruction, src_types, dst_types);
}

static void vsir_validate_ftou(struct validation_context *ctx, const struct vkd3d_shader_instruction *instruction)
{
    static const bool src_types[VSIR_DATA_TYPE_COUNT] =
    {
        [VSIR_DATA_F16] = true,
        [VSIR_DATA_F32] = true,
        [VSIR_DATA_F64] = true,
    };
    static const bool dst_types[VSIR_DATA_TYPE_COUNT] =
    {
        [VSIR_DATA_U32] = true,
        [VSIR_DATA_U64] = true,
    };

    vsir_validate_cast_operation(ctx, instruction, src_types, dst_types);
}

static void vsir_validate_if(struct validation_context *ctx, const struct vkd3d_shader_instruction *instruction)
{
    vsir_validate_cf_type(ctx, instruction, VSIR_CF_STRUCTURED);
    vsir_validator_push_block(ctx, VSIR_OP_IF);
}

static void vsir_validate_ifc(struct validation_context *ctx, const struct vkd3d_shader_instruction *instruction)
{
    vsir_validate_cf_type(ctx, instruction, VSIR_CF_STRUCTURED);
    vsir_validator_push_block(ctx, VSIR_OP_IF);
}

static void vsir_validate_ishl(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction)
{
    static const bool types[VSIR_DATA_TYPE_COUNT] =
    {
        [VSIR_DATA_I32] = true,
        [VSIR_DATA_I64] = true,
        [VSIR_DATA_U32] = true,
        [VSIR_DATA_U64] = true,
    };

    vsir_validate_shift_operation(ctx, instruction, types);
}

static void vsir_validate_ishr(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction)
{
    static const bool types[VSIR_DATA_TYPE_COUNT] =
    {
        [VSIR_DATA_I32] = true,
        [VSIR_DATA_I64] = true,
    };

    vsir_validate_shift_operation(ctx, instruction, types);
}

static void vsir_validate_itof(struct validation_context *ctx, const struct vkd3d_shader_instruction *instruction)
{
    static const bool src_types[VSIR_DATA_TYPE_COUNT] =
    {
        [VSIR_DATA_BOOL] = true,
        [VSIR_DATA_I32] = true,
        [VSIR_DATA_I64] = true,
    };
    static const bool dst_types[VSIR_DATA_TYPE_COUNT] =
    {
        [VSIR_DATA_F16] = true,
        [VSIR_DATA_F32] = true,
        [VSIR_DATA_F64] = true,
    };

    vsir_validate_cast_operation(ctx, instruction, src_types, dst_types);
}

static void vsir_validate_itoi(struct validation_context *ctx, const struct vkd3d_shader_instruction *instruction)
{
    static const bool types[VSIR_DATA_TYPE_COUNT] =
    {
        [VSIR_DATA_BOOL] = true,
        [VSIR_DATA_I32] = true,
        [VSIR_DATA_U32] = true,
        [VSIR_DATA_U64] = true,
    };

    vsir_validate_cast_operation(ctx, instruction, types, types);
}

static void vsir_validate_label(struct validation_context *ctx, const struct vkd3d_shader_instruction *instruction)
{
    if (instruction->src_count >= 1 && instruction->src[0].reg.type != VSIR_REGISTER_FUNCTIONBODY)
    {
        vsir_validate_cf_type(ctx, instruction, VSIR_CF_BLOCKS);
        if (!vsir_operand_is_label(&instruction->src[0].reg))
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_REGISTER_TYPE,
                    "Invalid register of type %#x in a LABEL instruction, expected LABEL.",
                    instruction->src[0].reg.type);
    }

    if (ctx->inside_block)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_CONTROL_FLOW,
                "Invalid LABEL instruction inside a block.");
    ctx->inside_block = true;
}

static void vsir_validate_loop(struct validation_context *ctx, const struct vkd3d_shader_instruction *instruction)
{
    vsir_validate_cf_type(ctx, instruction, VSIR_CF_STRUCTURED);
    vsir_validate_src_count(ctx, instruction, ctx->program->normalisation_level >= VSIR_NORMALISED_SM4 ? 0 : 2);
    vsir_validator_push_block(ctx, VSIR_OP_LOOP);
}

static void vsir_validate_nop(struct validation_context *ctx, const struct vkd3d_shader_instruction *instruction)
{
}

static void vsir_validate_phi(struct validation_context *ctx, const struct vkd3d_shader_instruction *instruction)
{
    unsigned int i, incoming_count;

    vsir_validate_cf_type(ctx, instruction, VSIR_CF_BLOCKS);

    vsir_validate_src_min_count(ctx, instruction, 2);

    if (instruction->src_count % 2 != 0)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SOURCE_COUNT,
                "Invalid source count %zu for a PHI instruction, it must be an even number.",
                instruction->src_count);
    incoming_count = instruction->src_count / 2;

    for (i = 0; i < incoming_count; ++i)
    {
        unsigned int value_idx = 2 * i;
        unsigned int label_idx = 2 * i + 1;

        if (!vsir_operand_is_constant_or_undef(&instruction->src[value_idx].reg)
                && !vsir_operand_is_ssa(&instruction->src[value_idx].reg))
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_REGISTER_TYPE,
                    "Invalid value register for incoming %u of type %#x in PHI instruction, "
                    "expected SSA, IMMCONST or IMMCONST64.", i, instruction->src[value_idx].reg.type);

        /* WINESKIN: the phis of a SPIR-V program join vectors too. */
        if (instruction->src[value_idx].reg.dimension != VSIR_DIMENSION_SCALAR
                && instruction->src[value_idx].reg.dimension != VSIR_DIMENSION_VEC4)
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_DIMENSION,
                    "Invalid value dimension %#x for incoming %u in PHI instruction, expected scalar.",
                    instruction->src[value_idx].reg.dimension, i);

        if (!vsir_operand_is_label(&instruction->src[label_idx].reg))
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_REGISTER_TYPE,
                    "Invalid label register for case %u of type %#x in PHI instruction, "
                    "expected LABEL.", i, instruction->src[value_idx].reg.type);
    }

    if (instruction->dst_count < 1)
        return;

    if (!vsir_operand_is_ssa(&instruction->dst[0].reg))
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_REGISTER_TYPE,
                "Invalid destination of type %#x in PHI instruction, expected SSA.",
                instruction->dst[0].reg.type);

    if (instruction->dst[0].reg.dimension != VSIR_DIMENSION_SCALAR
            && instruction->dst[0].reg.dimension != VSIR_DIMENSION_VEC4)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_DIMENSION,
                "Invalid destination dimension %#x in PHI instruction, expected scalar.",
                instruction->dst[0].reg.dimension);

    if (instruction->dst[0].modifiers != VKD3DSPDM_NONE)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_MODIFIERS,
                "Invalid modifiers %#x for the destination of a PHI instruction, expected none.",
                instruction->dst[0].modifiers);

    if (instruction->dst[0].shift != 0)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SHIFT,
                "Invalid shift %#x for the destination of a PHI instruction, expected none.",
                instruction->dst[0].shift);
}

static void vsir_validate_rep(struct validation_context *ctx, const struct vkd3d_shader_instruction *instruction)
{
    vsir_validate_cf_type(ctx, instruction, VSIR_CF_STRUCTURED);
    vsir_validator_push_block(ctx, VSIR_OP_REP);
}

static void vsir_validate_ret(struct validation_context *ctx, const struct vkd3d_shader_instruction *instruction)
{
    ctx->inside_block = false;
}

static void vsir_validate_throw_invalid_dst_type_error_with_flags(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction)
{
    enum vsir_data_type dst_data_type = instruction->dst[0].reg.data_type;

    validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_DATA_TYPE,
            "Invalid destination data type \"%s\" (%#x) for operation \"%s\" (%#x) with flags %#x.",
            vsir_data_type_get_name(dst_data_type, "<unknown>"), dst_data_type,
            vsir_opcode_get_name(instruction->opcode, "<unknown>"), instruction->opcode, instruction->flags);
}

static void vsir_validate_sample_info(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction)
{
    enum vsir_data_type dst_data_type = instruction->dst[0].reg.data_type;

    switch (dst_data_type)
    {
        case VSIR_DATA_F32:
        case VSIR_DATA_U32:
            if (!!(instruction->flags & VKD3DSI_SAMPLE_INFO_UINT) != (dst_data_type == VSIR_DATA_U32))
                vsir_validate_throw_invalid_dst_type_error_with_flags(ctx, instruction);
            break;

        default:
            vsir_validate_throw_invalid_dst_type_error_with_flags(ctx, instruction);
            break;
    }
}

static void vsir_validate_resinfo(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction)
{
    enum vsir_data_type dst_data_type = instruction->dst[0].reg.data_type;

    switch (dst_data_type)
    {
        case VSIR_DATA_F32:
        case VSIR_DATA_U32:
            if (!!(instruction->flags & VKD3DSI_RESINFO_UINT) != (dst_data_type == VSIR_DATA_U32))
                vsir_validate_throw_invalid_dst_type_error_with_flags(ctx, instruction);
            break;

        default:
            vsir_validate_throw_invalid_dst_type_error_with_flags(ctx, instruction);
            break;
    }
}

static void vsir_validate_switch(struct validation_context *ctx, const struct vkd3d_shader_instruction *instruction)
{
    vsir_validate_cf_type(ctx, instruction, VSIR_CF_STRUCTURED);
    vsir_validator_push_block(ctx, VSIR_OP_SWITCH);
}

static void vsir_validate_switch_monolithic(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction)
{
    unsigned int i, case_count;

    vsir_validate_cf_type(ctx, instruction, VSIR_CF_BLOCKS);

    /* Parameters are source, default label, merge label and
     * then pairs of constant value and case label. */

    if (!vsir_validate_src_min_count(ctx, instruction, 3))
        return;

    if (instruction->src_count % 2 != 1)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SOURCE_COUNT,
                "Invalid source count %zu for a monolithic SWITCH instruction, it must be an odd number.",
                instruction->src_count);

    if (!vsir_operand_is_label(&instruction->src[1].reg))
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_REGISTER_TYPE,
                "Invalid default label register of type %#x in monolithic SWITCH instruction, expected LABEL.",
                instruction->src[1].reg.type);

    if (!vsir_operand_is_label(&instruction->src[2].reg))
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_REGISTER_TYPE,
                "Invalid merge label register of type %#x in monolithic SWITCH instruction, expected LABEL.",
                instruction->src[2].reg.type);

    case_count = (instruction->src_count - 3) / 2;

    for (i = 0; i < case_count; ++i)
    {
        unsigned int value_idx = 3 + 2 * i;
        unsigned int label_idx = 3 + 2 * i + 1;

        if (!vsir_operand_is_constant(&instruction->src[value_idx].reg))
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_REGISTER_TYPE,
                    "Invalid value register for case %u of type %#x in monolithic SWITCH instruction, "
                    "expected IMMCONST or IMMCONST64.", i, instruction->src[value_idx].reg.type);

        if (!vsir_operand_is_label(&instruction->src[label_idx].reg))
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_REGISTER_TYPE,
                    "Invalid label register for case %u of type %#x in monolithic SWITCH instruction, "
                    "expected LABEL.", i, instruction->src[value_idx].reg.type);
    }

    ctx->inside_block = false;
}

static void vsir_validate_texdepth(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction)
{
    const struct vkd3d_shader_version *version = &ctx->program->shader_version;

    if (version->type != VKD3D_SHADER_TYPE_PIXEL)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_REGISTER_TYPE,
                "TEXDEPTH cannot be used in shader type %#x.", version->type);

    if (version->major != 1 || version->minor != 4)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_OPCODE,
                "TEXDEPTH cannot be used in version %u.%u.", version->major, version->minor);

    if (instruction->dst[0].write_mask != VKD3DSP_WRITEMASK_ALL)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_WRITE_MASK,
                "Invalid TEXDEPTH write mask %#x.", instruction->dst[0].write_mask);

    if (instruction->dst[0].reg.type != VSIR_REGISTER_TEMP)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_REGISTER_TYPE,
                "Invalid TEXDEPTH register type %#x.", instruction->dst[0].reg.type);

    if (instruction->dst[0].reg.idx[0].offset != 5)
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_INDEX,
                "Invalid TEXDEPTH register index %u.", instruction->dst[0].reg.idx[0].offset);

    /* Strictly not an elementwise operation, but we expect the dest to be float. */
    vsir_validate_float_elementwise_operation(ctx, instruction);
}

static void vsir_validate_ushr(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction)
{
    static const bool types[VSIR_DATA_TYPE_COUNT] =
    {
        [VSIR_DATA_U32] = true,
        [VSIR_DATA_U64] = true,
    };

    vsir_validate_shift_operation(ctx, instruction, types);
}

struct vsir_validator_instruction_desc
{
    unsigned int dst_param_count;
    unsigned int src_param_count;
    void (*validate)(struct validation_context *ctx, const struct vkd3d_shader_instruction *instruction);
};

static const struct vsir_validator_instruction_desc vsir_validator_instructions[] =
{
    [VSIR_OP_ABS] =                              {1,   1, vsir_validate_float_or_double_elementwise_operation},
    [VSIR_OP_ACOS] =                             {1,   1, vsir_validate_float_elementwise_operation},
    [VSIR_OP_ADD] =                              {1,   2, vsir_validate_float_elementwise_operation},
    [VSIR_OP_AND] =                              {1,   2, vsir_validate_logic_elementwise_operation},
    [VSIR_OP_ASIN] =                             {1,   1, vsir_validate_float_elementwise_operation},
    [VSIR_OP_ATAN] =                             {1,   1, vsir_validate_float_elementwise_operation},
    [VSIR_OP_BEM] =                              {1,   2, vsir_validate_bem},
    [VSIR_OP_BRANCH] =                           {0, ~0u, vsir_validate_branch},
    [VSIR_OP_DADD] =                             {1,   2, vsir_validate_double_elementwise_operation},
    [VSIR_OP_DCL_GS_INSTANCES] =                 {0,   0, vsir_validate_dcl_gs_instances},
    [VSIR_OP_DCL_HS_MAX_TESSFACTOR] =            {0,   0, vsir_validate_dcl_hs_max_tessfactor},
    [VSIR_OP_DCL_INDEX_RANGE] =                  {0,   0, vsir_validate_dcl_index_range},
    [VSIR_OP_DCL_INPUT] =                        {0,   0, vsir_validate_dcl_input},
    [VSIR_OP_DCL_INPUT_PRIMITIVE] =              {0,   0, vsir_validate_dcl_input_primitive},
    [VSIR_OP_DCL_INPUT_PS] =                     {0,   0, vsir_validate_dcl_input_ps},
    [VSIR_OP_DCL_INPUT_PS_SGV] =                 {0,   0, vsir_validate_dcl_input_ps_sgv},
    [VSIR_OP_DCL_INPUT_PS_SIV] =                 {0,   0, vsir_validate_dcl_input_ps_siv},
    [VSIR_OP_DCL_INPUT_SGV] =                    {0,   0, vsir_validate_dcl_input_sgv},
    [VSIR_OP_DCL_INPUT_SIV] =                    {0,   0, vsir_validate_dcl_input_siv},
    [VSIR_OP_DCL_OUTPUT] =                       {0,   0, vsir_validate_dcl_output},
    [VSIR_OP_DCL_OUTPUT_CONTROL_POINT_COUNT] =   {0,   0, vsir_validate_dcl_output_control_point_count},
    [VSIR_OP_DCL_OUTPUT_SIV] =                   {0,   0, vsir_validate_dcl_output_siv},
    [VSIR_OP_DCL_OUTPUT_TOPOLOGY] =              {0,   0, vsir_validate_dcl_output_topology},
    [VSIR_OP_DCL_TEMPS] =                        {0,   0, vsir_validate_dcl_temps},
    [VSIR_OP_DCL_TESSELLATOR_DOMAIN] =           {0,   0, vsir_validate_dcl_tessellator_domain},
    [VSIR_OP_DCL_TESSELLATOR_OUTPUT_PRIMITIVE] = {0,   0, vsir_validate_dcl_tessellator_output_primitive},
    [VSIR_OP_DCL_TESSELLATOR_PARTITIONING] =     {0,   0, vsir_validate_dcl_tessellator_partitioning},
    [VSIR_OP_DCL_VERTICES_OUT] =                 {0,   0, vsir_validate_dcl_vertices_out},
    [VSIR_OP_DDIV] =                             {1,   2, vsir_validate_double_elementwise_operation},
    [VSIR_OP_DEQO] =                             {1,   2, vsir_validate_double_comparison_operation},
    [VSIR_OP_DFMA] =                             {1,   3, vsir_validate_double_elementwise_operation},
    [VSIR_OP_DGEO] =                             {1,   2, vsir_validate_double_comparison_operation},
    [VSIR_OP_DIV] =                              {1,   2, vsir_validate_float_elementwise_operation},
    [VSIR_OP_DLT] =                              {1,   2, vsir_validate_double_comparison_operation},
    [VSIR_OP_DMAX] =                             {1,   2, vsir_validate_double_elementwise_operation},
    [VSIR_OP_DMIN] =                             {1,   2, vsir_validate_double_elementwise_operation},
    [VSIR_OP_DMOV] =                             {1,   1, vsir_validate_double_elementwise_operation},
    [VSIR_OP_DMUL] =                             {1,   2, vsir_validate_double_elementwise_operation},
    [VSIR_OP_DNE] =                              {1,   2, vsir_validate_double_comparison_operation},
    [VSIR_OP_DRCP] =                             {1,   1, vsir_validate_double_elementwise_operation},
    [VSIR_OP_DSX] =                              {1,   1, vsir_validate_float_elementwise_operation},
    [VSIR_OP_DSX_COARSE] =                       {1,   1, vsir_validate_float_elementwise_operation},
    [VSIR_OP_DSX_FINE] =                         {1,   1, vsir_validate_float_elementwise_operation},
    [VSIR_OP_DSY] =                              {1,   1, vsir_validate_float_elementwise_operation},
    [VSIR_OP_DSY_COARSE] =                       {1,   1, vsir_validate_float_elementwise_operation},
    [VSIR_OP_DSY_FINE] =                         {1,   1, vsir_validate_float_elementwise_operation},
    [VSIR_OP_ELSE] =                             {0,   0, vsir_validate_else},
    [VSIR_OP_ENDIF] =                            {0,   0, vsir_validate_endif},
    [VSIR_OP_ENDLOOP] =                          {0,   0, vsir_validate_endloop},
    [VSIR_OP_ENDREP] =                           {0,   0, vsir_validate_endrep},
    [VSIR_OP_ENDSWITCH] =                        {0,   0, vsir_validate_endswitch},
    [VSIR_OP_EQO] =                              {1,   2, vsir_validate_float_comparison_operation},
    [VSIR_OP_EQU] =                              {1,   2, vsir_validate_float_comparison_operation},
    [VSIR_OP_EXP] =                              {1,   1, vsir_validate_float_elementwise_operation},
    [VSIR_OP_FRC] =                              {1,   1, vsir_validate_float_elementwise_operation},
    [VSIR_OP_FREM] =                             {1,   2, vsir_validate_float_elementwise_operation},
    [VSIR_OP_FTOI] =                             {1,   1, vsir_validate_ftoi},
    [VSIR_OP_FTOU] =                             {1,   1, vsir_validate_ftou},
    [VSIR_OP_GEO] =                              {1,   2, vsir_validate_float_comparison_operation},
    [VSIR_OP_GEU] =                              {1,   2, vsir_validate_float_comparison_operation},
    [VSIR_OP_HCOS] =                             {1,   1, vsir_validate_float_elementwise_operation},
    [VSIR_OP_HSIN] =                             {1,   1, vsir_validate_float_elementwise_operation},
    [VSIR_OP_HS_CONTROL_POINT_PHASE] =           {0,   0, vsir_validate_hull_shader_phase},
    [VSIR_OP_HS_DECLS] =                         {0,   0, vsir_validate_hull_shader_phase},
    [VSIR_OP_HS_FORK_PHASE] =                    {0,   0, vsir_validate_hull_shader_phase},
    [VSIR_OP_HS_JOIN_PHASE] =                    {0,   0, vsir_validate_hull_shader_phase},
    [VSIR_OP_HTAN] =                             {1,   1, vsir_validate_float_elementwise_operation},
    [VSIR_OP_IADD] =                             {1,   2, vsir_validate_integer_elementwise_operation},
    [VSIR_OP_IDIV] =                             {1,   2, vsir_validate_signed_integer_elementwise_operation},
    [VSIR_OP_IEQ] =                              {1,   2, vsir_validate_integer_comparison_operation},
    [VSIR_OP_IF] =                               {0,   1, vsir_validate_if},
    [VSIR_OP_IFC] =                              {0,   2, vsir_validate_ifc},
    [VSIR_OP_IGE] =                              {1,   2, vsir_validate_signed_integer_comparison_operation},
    [VSIR_OP_ILT] =                              {1,   2, vsir_validate_signed_integer_comparison_operation},
    [VSIR_OP_IMAD] =                             {1,   3, vsir_validate_integer_elementwise_operation},
    [VSIR_OP_IMAX] =                             {1,   2, vsir_validate_signed_integer_elementwise_operation},
    [VSIR_OP_IMIN] =                             {1,   2, vsir_validate_signed_integer_elementwise_operation},
    [VSIR_OP_INE] =                              {1,   2, vsir_validate_integer_comparison_operation},
    [VSIR_OP_INEG] =                             {1,   1, vsir_validate_integer_elementwise_operation},
    [VSIR_OP_IREM] =                             {1,   2, vsir_validate_signed_integer_elementwise_operation},
    [VSIR_OP_ISFINITE] =                         {1,   1, vsir_validate_float_comparison_operation},
    [VSIR_OP_ISHL] =                             {1,   2, vsir_validate_ishl},
    [VSIR_OP_ISHR] =                             {1,   2, vsir_validate_ishr},
    [VSIR_OP_ISINF] =                            {1,   1, vsir_validate_float_comparison_operation},
    [VSIR_OP_ISNAN] =                            {1,   1, vsir_validate_float_comparison_operation},
    [VSIR_OP_ITOF] =                             {1,   1, vsir_validate_itof},
    [VSIR_OP_ITOI] =                             {1,   1, vsir_validate_itoi},
    [VSIR_OP_LABEL] =                            {0,   1, vsir_validate_label},
    [VSIR_OP_LOG] =                              {1,   1, vsir_validate_float_elementwise_operation},
    [VSIR_OP_LOOP] =                             {0, ~0u, vsir_validate_loop},
    [VSIR_OP_LTO] =                              {1,   2, vsir_validate_float_comparison_operation},
    [VSIR_OP_LTU] =                              {1,   2, vsir_validate_float_comparison_operation},
    [VSIR_OP_MAD] =                              {1,   3, vsir_validate_float_elementwise_operation},
    [VSIR_OP_MAX] =                              {1,   2, vsir_validate_float_elementwise_operation},
    [VSIR_OP_MIN] =                              {1,   2, vsir_validate_float_elementwise_operation},
    [VSIR_OP_MUL] =                              {1,   2, vsir_validate_float_elementwise_operation},
    [VSIR_OP_NEG] =                              {1,   1, vsir_validate_float_or_double_elementwise_operation},
    [VSIR_OP_NEO] =                              {1,   2, vsir_validate_float_comparison_operation},
    [VSIR_OP_NEU] =                              {1,   2, vsir_validate_float_comparison_operation},
    [VSIR_OP_NOP] =                              {0,   0, vsir_validate_nop},
    [VSIR_OP_NOT] =                              {1,   1, vsir_validate_logic_elementwise_operation},
    [VSIR_OP_OR] =                               {1,   2, vsir_validate_logic_elementwise_operation},
    [VSIR_OP_ORD] =                              {1,   2, vsir_validate_float_comparison_operation},
    [VSIR_OP_PHI] =                              {1, ~0u, vsir_validate_phi},
    [VSIR_OP_RCP] =                              {1,   1, vsir_validate_float_elementwise_operation},
    [VSIR_OP_REP] =                              {0,   1, vsir_validate_rep},
    [VSIR_OP_RESINFO] =                          {1,   2, vsir_validate_resinfo},
    [VSIR_OP_RET] =                              {0,   0, vsir_validate_ret},
    [VSIR_OP_ROUND_NE] =                         {1,   1, vsir_validate_float_elementwise_operation},
    [VSIR_OP_ROUND_NI] =                         {1,   1, vsir_validate_float_elementwise_operation},
    [VSIR_OP_SAMPLE_INFO] =                      {1,   1, vsir_validate_sample_info},
    [VSIR_OP_SATURATE] =                         {1,   1, vsir_validate_float_or_double_elementwise_operation},
    [VSIR_OP_SWITCH] =                           {0,   1, vsir_validate_switch},
    [VSIR_OP_SWITCH_MONOLITHIC] =                {0, ~0u, vsir_validate_switch_monolithic},
    [VSIR_OP_TEXDEPTH] =                         {1,   0, vsir_validate_texdepth},
    [VSIR_OP_USHR] =                             {1,   2, vsir_validate_ushr},
};

static void vsir_validate_instruction(struct validation_context *ctx,
        const struct vkd3d_shader_instruction *instruction)
{
    const struct vkd3d_shader_version *version = &ctx->program->shader_version;
    size_t i;

    for (i = 0; i < instruction->dst_count; ++i)
    {
        vsir_validate_dst_operand(ctx, &instruction->dst[i]);
    }

    for (i = 0; i < instruction->src_count; ++i)
    {
        vsir_validate_src_operand(ctx, &instruction->src[i]);
    }

    if (instruction->opcode >= VSIR_OP_INVALID)
    {
        validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_OPCODE,
                "Invalid opcode %#x.", instruction->opcode);
    }

    if (version->type == VKD3D_SHADER_TYPE_HULL && ctx->phase == VSIR_OP_INVALID)
    {
        switch (instruction->opcode)
        {
            case VSIR_OP_NOP:
            case VSIR_OP_HS_DECLS:
            case VSIR_OP_HS_CONTROL_POINT_PHASE:
            case VSIR_OP_HS_FORK_PHASE:
            case VSIR_OP_HS_JOIN_PHASE:
                break;

            default:
                if (!vsir_instruction_is_dcl(instruction))
                    validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_OPCODE,
                            "Instruction \"%s\" (%#x) appears before any phase instruction in a hull shader.",
                            vsir_opcode_get_name(instruction->opcode, "<unknown>"), instruction->opcode);
                break;
        }
    }

    if (ctx->program->cf_type == VSIR_CF_BLOCKS && !ctx->inside_block)
    {
        switch (instruction->opcode)
        {
            case VSIR_OP_NOP:
            case VSIR_OP_LABEL:
            case VSIR_OP_HS_DECLS:
            case VSIR_OP_HS_CONTROL_POINT_PHASE:
            case VSIR_OP_HS_FORK_PHASE:
            case VSIR_OP_HS_JOIN_PHASE:
                break;

            default:
                if (!vsir_instruction_is_dcl(instruction))
                    validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_CONTROL_FLOW,
                            "Invalid instruction \"%s\" (%#x) outside any block.",
                            vsir_opcode_get_name(instruction->opcode, "<unknown>"), instruction->opcode);
                break;
        }
    }

    if (instruction->opcode < ARRAY_SIZE(vsir_validator_instructions))
    {
        const struct vsir_validator_instruction_desc *desc;

        desc = &vsir_validator_instructions[instruction->opcode];

        if (desc->validate)
        {
            if (desc->dst_param_count != ~0u)
                vsir_validate_dst_count(ctx, instruction, desc->dst_param_count);
            if (desc->src_param_count != ~0u)
                vsir_validate_src_count(ctx, instruction, desc->src_param_count);
            desc->validate(ctx, instruction);
        }
    }
}

static void vsir_program_validate_update_src_operand_owner(struct validation_context *ctx,
        struct vsir_src_operand *src, bool reset, size_t owner_index)
{
    if (!src)
        return;

    if (reset)
    {
        src->owner_index = 0;
        return;
    }

    if (src->owner_index)
    {
        if (src->owner_index == owner_index)
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_MULTIPLE_SRC_OPERAND_OWNERS,
                    "Source operand is used more than once by this instruction.");
        else
            validator_error(ctx, VKD3D_SHADER_ERROR_VSIR_MULTIPLE_SRC_OPERAND_OWNERS,
                    "Source operand is used by more than one instruction, first one is %zu.", src->owner_index);
        return;
    }
    src->owner_index = owner_index;
}

static enum vkd3d_result vsir_program_validate_src_operands_owners(
        struct validation_context *ctx, struct vsir_program *program)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct vkd3d_shader_instruction *ins;
    struct vsir_src_operand *src;
    struct vsir_dst_operand *dst;

    for (unsigned int t = 0; t < 2; ++t)
    {
        ctx->invalid_instruction_idx = false;
        ctx->instruction_idx = 0;
        for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
        {
            ctx->location = ins->location;
            for (unsigned int i = 0; i < ins->src_count; ++i)
            {
                src = &ins->src[i];
                vsir_program_validate_update_src_operand_owner(ctx, src, !t, ctx->instruction_idx + 1);
                for (unsigned int k = 0; k < src->reg.idx_count; ++k)
                {
                    vsir_program_validate_update_src_operand_owner(ctx,
                            src->reg.idx[k].rel_addr, !t, ctx->instruction_idx + 1);
                }
            }
            for (unsigned int i = 0; i < ins->dst_count; ++i)
            {
                dst = &ins->dst[i];
                for (unsigned int k = 0; k < dst->reg.idx_count; ++k)
                {
                    vsir_program_validate_update_src_operand_owner(ctx,
                            dst->reg.idx[k].rel_addr, !t, ctx->instruction_idx + 1);
                }
            }
            ++ctx->instruction_idx;
        }
    }
    ctx->invalid_instruction_idx = true;

    return ctx->status;
}

enum vkd3d_result vsir_program_validate(struct vsir_program *program, uint64_t config_flags,
        const char *source_name, struct vkd3d_shader_message_context *message_context)
{
    struct validation_context ctx =
    {
        .message_context = message_context,
        .program = program,
        .location = {.source_name = source_name},
        .status = VKD3D_OK,
        .phase = VSIR_OP_INVALID,
        .invalid_instruction_idx = true,
        .outer_tess_idxs[0] = ~0u,
        .outer_tess_idxs[1] = ~0u,
        .outer_tess_idxs[2] = ~0u,
        .outer_tess_idxs[3] = ~0u,
        .inner_tess_idxs[0] = ~0u,
        .inner_tess_idxs[1] = ~0u,
    };
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct vkd3d_shader_instruction *ins;
    unsigned int i;

    if (!(config_flags & VKD3D_SHADER_CONFIG_FLAG_FORCE_VALIDATION))
        return VKD3D_OK;

    switch (program->shader_version.type)
    {
        case VKD3D_SHADER_TYPE_HULL:
        case VKD3D_SHADER_TYPE_DOMAIN:
            if (program->tess_domain == VKD3D_TESSELLATOR_DOMAIN_INVALID
                    || program->tess_domain >= VKD3D_TESSELLATOR_DOMAIN_COUNT)
                validator_error(&ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_TESSELLATION,
                        "Invalid tessellation domain %#x.", program->tess_domain);
            break;

        default:
            if (program->patch_constant_signature.element_count != 0)
                validator_error(&ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SIGNATURE,
                        "Patch constant signature is only valid for hull and domain shaders.");

            if (program->tess_domain != VKD3D_TESSELLATOR_DOMAIN_INVALID)
                validator_error(&ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_TESSELLATION,
                        "Invalid tessellation domain %#x.", program->tess_domain);
    }

    switch (program->shader_version.type)
    {
        case VKD3D_SHADER_TYPE_DOMAIN:
            break;

        case VKD3D_SHADER_TYPE_HULL:
        case VKD3D_SHADER_TYPE_GEOMETRY:
            if (program->input_control_point_count == 0)
                validator_error(&ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SIGNATURE,
                        "Invalid zero input control point count.");
            break;

        default:
            if (program->input_control_point_count != 0)
                validator_error(&ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SIGNATURE,
                        "Invalid input control point count %u.",
                        program->input_control_point_count);
    }

    switch (program->shader_version.type)
    {
        case VKD3D_SHADER_TYPE_HULL:
            break;

        default:
            if (program->output_control_point_count != 0)
                validator_error(&ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SIGNATURE,
                        "Invalid output control point count %u.",
                        program->output_control_point_count);
    }

    vsir_validate_signature(&ctx, &program->input_signature,
            &ctx.input_signature_data, SIGNATURE_TYPE_INPUT);
    vsir_validate_signature(&ctx, &program->output_signature,
            &ctx.output_signature_data, SIGNATURE_TYPE_OUTPUT);
    vsir_validate_signature(&ctx, &program->patch_constant_signature,
            &ctx.patch_constant_signature_data, SIGNATURE_TYPE_PATCH_CONSTANT);

    for (i = 0; i < sizeof(program->io_dcls) * CHAR_BIT; ++i)
    {
        if (!bitmap_is_set(program->io_dcls, i))
            continue;

        switch (i)
        {
            /* Input registers */
            case VSIR_REGISTER_PRIMID:
            case VSIR_REGISTER_FORKINSTID:
            case VSIR_REGISTER_JOININSTID:
            case VSIR_REGISTER_THREADID:
            case VSIR_REGISTER_THREADGROUPID:
            case VSIR_REGISTER_LOCALTHREADID:
            case VSIR_REGISTER_LOCALTHREADINDEX:
            case VSIR_REGISTER_COVERAGE:
            case VSIR_REGISTER_TESSCOORD:
            case VSIR_REGISTER_OUTPOINTID:
            case VSIR_REGISTER_GSINSTID:
            case VSIR_REGISTER_WAVELANECOUNT:
            case VSIR_REGISTER_WAVELANEINDEX:
            /* Output registers */
            case VSIR_REGISTER_DEPTHOUT:
            case VSIR_REGISTER_SAMPLEMASK:
            case VSIR_REGISTER_DEPTHOUTGE:
            case VSIR_REGISTER_DEPTHOUTLE:
            case VSIR_REGISTER_OUTSTENCILREF:
                break;

            default:
                validator_error(&ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SIGNATURE,
                        "Invalid input/output declaration %u.", i);
        }
    }

    vsir_validate_descriptors(&ctx);

    if (!(ctx.temps = vkd3d_calloc(ctx.program->temp_count, sizeof(*ctx.temps))))
        goto fail;

    if (!(ctx.ssas = vkd3d_calloc(ctx.program->ssa_count, sizeof(*ctx.ssas))))
        goto fail;

    vsir_program_validate_src_operands_owners(&ctx, program);

    ctx.invalid_instruction_idx = false;
    ctx.instruction_idx = 0;
    for (ins = vsir_program_iterator_head(&it); ins && ctx.status != VKD3D_ERROR_OUT_OF_MEMORY;
            ins = vsir_program_iterator_next(&it))
    {
        ctx.location = ins->location;
        vsir_validate_instruction(&ctx, ins);
        ++ctx.instruction_idx;
    }

    ctx.invalid_instruction_idx = true;
    ctx.location = (struct vkd3d_shader_location){.source_name = source_name};

    if (ctx.depth != 0)
        validator_error(&ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_CONTROL_FLOW, "%zu nested blocks were not closed.", ctx.depth);

    if (ctx.inside_block)
        validator_error(&ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_CONTROL_FLOW, "Last block was not closed.");

    for (i = 0; i < ctx.program->ssa_count; ++i)
    {
        struct validation_context_ssa_data *data = &ctx.ssas[i];

        if ((data->write_mask | data->read_mask) != data->write_mask)
            validator_error(&ctx, VKD3D_SHADER_ERROR_VSIR_INVALID_SSA_USAGE,
                    "SSA register %u has invalid read mask %#x, which is not a subset of the write mask %#x "
                    "at the point of definition.", i, data->read_mask, data->write_mask);
    }

    vkd3d_free(ctx.blocks);
    vkd3d_free(ctx.temps);
    vkd3d_free(ctx.ssas);

    return ctx.status;

fail:
    vkd3d_free(ctx.blocks);
    vkd3d_free(ctx.temps);
    vkd3d_free(ctx.ssas);

    return VKD3D_ERROR_OUT_OF_MEMORY;
}

#define vsir_transform(ctx, step) vsir_transform_(ctx, #step, step)
static void vsir_transform_(
        struct vsir_transformation_context *ctx, const char *step_name,
        enum vkd3d_result (*step)(struct vsir_program *program, struct vsir_transformation_context *ctx))
{
    if (ctx->result < 0)
        return;

    if ((ctx->result = step(ctx->program, ctx)) < 0)
    {
        WARN("Transformation \"%s\" failed with result %d.\n", step_name, ctx->result);
        if (TRACE_ON())
            vsir_program_trace(ctx->program);
        return;
    }

    if ((ctx->result = vsir_program_validate(ctx->program, ctx->config_flags,
            ctx->compile_info->source_name, ctx->message_context)) < 0)
    {
        WARN("Validation failed with result %d after transformation \"%s\".\n", ctx->result, step_name);
        if (TRACE_ON())
            vsir_program_trace(ctx->program);
        return;
    }
}

static bool vsir_instruction_has_side_effects(const struct vkd3d_shader_instruction *ins)
{
    switch (ins->opcode)
    {
        case VSIR_OP_ABS:
        case VSIR_OP_ACOS:
        case VSIR_OP_ADD:
        case VSIR_OP_AND:
        case VSIR_OP_ASIN:
        case VSIR_OP_ATAN:
        case VSIR_OP_BEM:
        case VSIR_OP_BFI:
        case VSIR_OP_BFREV:
        case VSIR_OP_BUFINFO:
        case VSIR_OP_CHECK_ACCESS_FULLY_MAPPED:
        case VSIR_OP_CMP:
        case VSIR_OP_CND:
        case VSIR_OP_COS:
        case VSIR_OP_COUNTBITS:
        case VSIR_OP_CRS:
        case VSIR_OP_DADD:
        case VSIR_OP_DDIV:
        case VSIR_OP_DEF:
        case VSIR_OP_DEFB:
        case VSIR_OP_DEFI:
        case VSIR_OP_DEQO:
        case VSIR_OP_DFMA:
        case VSIR_OP_DGEO:
        case VSIR_OP_DIV:
        case VSIR_OP_DLT:
        case VSIR_OP_DMAX:
        case VSIR_OP_DMIN:
        case VSIR_OP_DMOV:
        case VSIR_OP_DMOVC:
        case VSIR_OP_DMUL:
        case VSIR_OP_DNE:
        case VSIR_OP_DP2:
        case VSIR_OP_DP2ADD:
        case VSIR_OP_DP3:
        case VSIR_OP_DP4:
        case VSIR_OP_DRCP:
        case VSIR_OP_DST:
        case VSIR_OP_DSX:
        case VSIR_OP_DSX_COARSE:
        case VSIR_OP_DSX_FINE:
        case VSIR_OP_DSY:
        case VSIR_OP_DSY_COARSE:
        case VSIR_OP_DSY_FINE:
        case VSIR_OP_DTOF:
        case VSIR_OP_DTOI:
        case VSIR_OP_DTOU:
        case VSIR_OP_EQO:
        case VSIR_OP_EQU:
        case VSIR_OP_EVAL_CENTROID:
        case VSIR_OP_EVAL_SAMPLE_INDEX:
        case VSIR_OP_EVAL_SNAPPED: /* WINESKIN */
        case VSIR_OP_EXP:
        case VSIR_OP_EXPP:
        case VSIR_OP_F16TOF32:
        case VSIR_OP_F32TOF16:
        case VSIR_OP_FIRSTBIT_HI:
        case VSIR_OP_FIRSTBIT_LO:
        case VSIR_OP_FIRSTBIT_SHI:
        case VSIR_OP_FRC:
        case VSIR_OP_FREM:
        case VSIR_OP_FTOD:
        case VSIR_OP_FTOI:
        case VSIR_OP_FTOU:
        case VSIR_OP_GATHER4:
        case VSIR_OP_GATHER4_C:
        case VSIR_OP_GATHER4_C_S:
        case VSIR_OP_GATHER4_PO:
        case VSIR_OP_GATHER4_PO_C:
        case VSIR_OP_GATHER4_PO_C_S:
        case VSIR_OP_GATHER4_PO_S:
        case VSIR_OP_GATHER4_S:
        case VSIR_OP_GEO:
        case VSIR_OP_GEU:
        case VSIR_OP_HCOS:
        case VSIR_OP_HSIN:
        case VSIR_OP_HTAN:
        case VSIR_OP_IADD:
        case VSIR_OP_IBFE:
        case VSIR_OP_IDIV:
        case VSIR_OP_IEQ:
        case VSIR_OP_IGE:
        case VSIR_OP_ILOG2:
        case VSIR_OP_ILT:
        case VSIR_OP_IMAD:
        case VSIR_OP_IMAX:
        case VSIR_OP_IMIN:
        case VSIR_OP_IMUL:
        case VSIR_OP_IMUL_LOW:
        case VSIR_OP_INE:
        case VSIR_OP_INEG:
        case VSIR_OP_IREM:
        case VSIR_OP_ISFINITE:
        case VSIR_OP_ISHL:
        case VSIR_OP_ISHR:
        case VSIR_OP_ISINF:
        case VSIR_OP_ISNAN:
        case VSIR_OP_ITOD:
        case VSIR_OP_ITOF:
        case VSIR_OP_ITOI:
        case VSIR_OP_LD:
        case VSIR_OP_LD2DMS:
        case VSIR_OP_LD2DMS_S:
        case VSIR_OP_LD_RAW:
        case VSIR_OP_LD_RAW_S:
        case VSIR_OP_LD_S:
        case VSIR_OP_LD_STRUCTURED:
        case VSIR_OP_LD_STRUCTURED_S:
        case VSIR_OP_LD_UAV_TYPED:
        case VSIR_OP_LD_UAV_TYPED_S:
        case VSIR_OP_LIT:
        case VSIR_OP_LOD:
        case VSIR_OP_LOG:
        case VSIR_OP_LOGP:
        case VSIR_OP_LRP:
        case VSIR_OP_LTO:
        case VSIR_OP_LTU:
        case VSIR_OP_M3x2:
        case VSIR_OP_M3x3:
        case VSIR_OP_M3x4:
        case VSIR_OP_M4x3:
        case VSIR_OP_M4x4:
        case VSIR_OP_MAD:
        case VSIR_OP_MAX:
        case VSIR_OP_MIN:
        case VSIR_OP_MOV:
        case VSIR_OP_MOVA:
        case VSIR_OP_MOVC:
        case VSIR_OP_MSAD:
        case VSIR_OP_MUL:
        case VSIR_OP_NEG:
        case VSIR_OP_NEO:
        case VSIR_OP_NEU:
        case VSIR_OP_NOP:
        case VSIR_OP_NOT:
        case VSIR_OP_NRM:
        case VSIR_OP_OR:
        case VSIR_OP_ORD:
        case VSIR_OP_PHI:
        case VSIR_OP_POW:
        case VSIR_OP_QUAD_READ_ACROSS_D:
        case VSIR_OP_QUAD_READ_ACROSS_X:
        case VSIR_OP_QUAD_READ_ACROSS_Y:
        case VSIR_OP_QUAD_READ_LANE_AT:
        case VSIR_OP_RCP:
        case VSIR_OP_RESINFO:
        case VSIR_OP_ROUND_NE:
        case VSIR_OP_ROUND_NI:
        case VSIR_OP_ROUND_PI:
        case VSIR_OP_ROUND_Z:
        case VSIR_OP_RSQ:
        case VSIR_OP_SAMPLE:
        case VSIR_OP_SAMPLE_B:
        case VSIR_OP_SAMPLE_B_CL_S:
        case VSIR_OP_SAMPLE_C:
        case VSIR_OP_SAMPLE_C_CL_S:
        case VSIR_OP_SAMPLE_C_LZ:
        case VSIR_OP_SAMPLE_C_LZ_S:
        case VSIR_OP_SAMPLE_CL_S:
        case VSIR_OP_SAMPLE_GRAD:
        case VSIR_OP_SAMPLE_GRAD_CL_S:
        case VSIR_OP_SAMPLE_INFO:
        case VSIR_OP_SAMPLE_LOD:
        case VSIR_OP_SAMPLE_LOD_S:
        case VSIR_OP_SAMPLE_POS:
        case VSIR_OP_SATURATE:
        case VSIR_OP_SETP:
        case VSIR_OP_SGE:
        case VSIR_OP_SGN:
        case VSIR_OP_SIN:
        case VSIR_OP_SINCOS:
        case VSIR_OP_SLT:
        case VSIR_OP_SQRT:
        case VSIR_OP_SUB:
        case VSIR_OP_SWAPC:
        case VSIR_OP_TAN:
        case VSIR_OP_TEX:
        case VSIR_OP_TEXBEM:
        case VSIR_OP_TEXBEML:
        case VSIR_OP_TEXCOORD:
        case VSIR_OP_TEXCRD:
        case VSIR_OP_TEXDEPTH:
        case VSIR_OP_TEXDP3:
        case VSIR_OP_TEXDP3TEX:
        case VSIR_OP_TEXLD:
        case VSIR_OP_TEXLDD:
        case VSIR_OP_TEXLDL:
        case VSIR_OP_TEXM3x2DEPTH:
        case VSIR_OP_TEXM3x2PAD:
        case VSIR_OP_TEXM3x2TEX:
        case VSIR_OP_TEXM3x3:
        case VSIR_OP_TEXM3x3DIFF:
        case VSIR_OP_TEXM3x3PAD:
        case VSIR_OP_TEXM3x3SPEC:
        case VSIR_OP_TEXM3x3TEX:
        case VSIR_OP_TEXM3x3VSPEC:
        case VSIR_OP_TEXREG2AR:
        case VSIR_OP_TEXREG2GB:
        case VSIR_OP_TEXREG2RGB:
        case VSIR_OP_UBFE:
        case VSIR_OP_UDIV:
        case VSIR_OP_UDIV_SIMPLE:
        case VSIR_OP_UGE:
        case VSIR_OP_ULOG2:
        case VSIR_OP_ULT:
        case VSIR_OP_UMAX:
        case VSIR_OP_UMIN:
        case VSIR_OP_UMUL:
        case VSIR_OP_UNO:
        case VSIR_OP_UREM:
        case VSIR_OP_USHR:
        case VSIR_OP_UTOD:
        case VSIR_OP_UTOF:
        case VSIR_OP_UTOU:
        case VSIR_OP_WAVE_ACTIVE_ALL_EQUAL:
        case VSIR_OP_WAVE_ACTIVE_BALLOT:
        case VSIR_OP_WAVE_ACTIVE_BIT_AND:
        case VSIR_OP_WAVE_ACTIVE_BIT_OR:
        case VSIR_OP_WAVE_ACTIVE_BIT_XOR:
        case VSIR_OP_WAVE_ALL_BIT_COUNT:
        case VSIR_OP_WAVE_ALL_TRUE:
        case VSIR_OP_WAVE_ANY_TRUE:
        case VSIR_OP_WAVE_IS_FIRST_LANE:
        case VSIR_OP_WAVE_OP_ADD:
        case VSIR_OP_WAVE_OP_IMAX:
        case VSIR_OP_WAVE_OP_IMIN:
        case VSIR_OP_WAVE_OP_MAX:
        case VSIR_OP_WAVE_OP_MIN:
        case VSIR_OP_WAVE_OP_MUL:
        case VSIR_OP_WAVE_OP_UMAX:
        case VSIR_OP_WAVE_OP_UMIN:
        case VSIR_OP_WAVE_PREFIX_BIT_COUNT:
        case VSIR_OP_WAVE_READ_LANE_AT:
        case VSIR_OP_WAVE_READ_LANE_FIRST:
        case VSIR_OP_XOR:
            return false;

        case VSIR_OP_ATOMIC_AND:
        case VSIR_OP_ATOMIC_CMP_STORE:
        case VSIR_OP_ATOMIC_IADD:
        case VSIR_OP_ATOMIC_IMAX:
        case VSIR_OP_ATOMIC_IMIN:
        case VSIR_OP_ATOMIC_OR:
        case VSIR_OP_ATOMIC_UMAX:
        case VSIR_OP_ATOMIC_UMIN:
        case VSIR_OP_ATOMIC_XOR:
        case VSIR_OP_BRANCH:
        case VSIR_OP_BREAK:
        case VSIR_OP_BREAKC:
        case VSIR_OP_BREAKP:
        case VSIR_OP_CALL:
        case VSIR_OP_CALLNZ:
        case VSIR_OP_CASE:
        case VSIR_OP_CONTINUE:
        case VSIR_OP_CONTINUEP:
        case VSIR_OP_CUT:
        case VSIR_OP_CUT_STREAM:
        case VSIR_OP_DCL:
        case VSIR_OP_DCL_CONSTANT_BUFFER:
        case VSIR_OP_DCL_FUNCTION_BODY:
        case VSIR_OP_DCL_FUNCTION_TABLE:
        case VSIR_OP_DCL_GLOBAL_FLAGS:
        case VSIR_OP_DCL_GS_INSTANCES:
        case VSIR_OP_DCL_HS_FORK_PHASE_INSTANCE_COUNT:
        case VSIR_OP_DCL_HS_JOIN_PHASE_INSTANCE_COUNT:
        case VSIR_OP_DCL_HS_MAX_TESSFACTOR:
        case VSIR_OP_DCL_IMMEDIATE_CONSTANT_BUFFER:
        case VSIR_OP_DCL_INDEX_RANGE:
        case VSIR_OP_DCL_INDEXABLE_TEMP:
        case VSIR_OP_DCL_INPUT:
        case VSIR_OP_DCL_INPUT_CONTROL_POINT_COUNT:
        case VSIR_OP_DCL_INPUT_PRIMITIVE:
        case VSIR_OP_DCL_INPUT_PS:
        case VSIR_OP_DCL_INPUT_PS_SGV:
        case VSIR_OP_DCL_INPUT_PS_SIV:
        case VSIR_OP_DCL_INPUT_SGV:
        case VSIR_OP_DCL_INPUT_SIV:
        case VSIR_OP_DCL_INTERFACE:
        case VSIR_OP_DCL_OUTPUT:
        case VSIR_OP_DCL_OUTPUT_CONTROL_POINT_COUNT:
        case VSIR_OP_DCL_OUTPUT_SGV:
        case VSIR_OP_DCL_OUTPUT_SIV:
        case VSIR_OP_DCL_OUTPUT_TOPOLOGY:
        case VSIR_OP_DCL_RESOURCE_RAW:
        case VSIR_OP_DCL_RESOURCE_STRUCTURED:
        case VSIR_OP_DCL_SAMPLER:
        case VSIR_OP_DCL_STREAM:
        case VSIR_OP_DCL_TEMPS:
        case VSIR_OP_DCL_TESSELLATOR_DOMAIN:
        case VSIR_OP_DCL_TESSELLATOR_OUTPUT_PRIMITIVE:
        case VSIR_OP_DCL_TESSELLATOR_PARTITIONING:
        case VSIR_OP_DCL_TGSM_RAW:
        case VSIR_OP_DCL_TGSM_STRUCTURED:
        case VSIR_OP_DCL_THREAD_GROUP:
        case VSIR_OP_DCL_UAV_RAW:
        case VSIR_OP_DCL_UAV_STRUCTURED:
        case VSIR_OP_DCL_UAV_TYPED:
        case VSIR_OP_DCL_VERTICES_OUT:
        case VSIR_OP_DEFAULT:
        case VSIR_OP_DISCARD:
        case VSIR_OP_ELSE:
        case VSIR_OP_EMIT:
        case VSIR_OP_EMIT_STREAM:
        case VSIR_OP_ENDIF:
        case VSIR_OP_ENDLOOP:
        case VSIR_OP_ENDREP:
        case VSIR_OP_ENDSWITCH:
        case VSIR_OP_FCALL:
        case VSIR_OP_HS_CONTROL_POINT_PHASE:
        case VSIR_OP_HS_DECLS:
        case VSIR_OP_HS_FORK_PHASE:
        case VSIR_OP_HS_JOIN_PHASE:
        case VSIR_OP_IF:
        case VSIR_OP_IFC:
        case VSIR_OP_IMM_ATOMIC_ALLOC:
        case VSIR_OP_IMM_ATOMIC_AND:
        case VSIR_OP_IMM_ATOMIC_CMP_EXCH:
        case VSIR_OP_IMM_ATOMIC_CONSUME:
        case VSIR_OP_IMM_ATOMIC_EXCH:
        case VSIR_OP_IMM_ATOMIC_IADD:
        case VSIR_OP_IMM_ATOMIC_IMAX:
        case VSIR_OP_IMM_ATOMIC_IMIN:
        case VSIR_OP_IMM_ATOMIC_OR:
        case VSIR_OP_IMM_ATOMIC_UMAX:
        case VSIR_OP_IMM_ATOMIC_UMIN:
        case VSIR_OP_IMM_ATOMIC_XOR:
        case VSIR_OP_LABEL:
        case VSIR_OP_LOOP:
        case VSIR_OP_PHASE:
        case VSIR_OP_REP:
        case VSIR_OP_RET:
        case VSIR_OP_RETP:
        case VSIR_OP_STORE_RAW:
        case VSIR_OP_STORE_STRUCTURED:
        case VSIR_OP_STORE_UAV_TYPED:
        case VSIR_OP_SWITCH:
        case VSIR_OP_SWITCH_MONOLITHIC:
        case VSIR_OP_SYNC:
        case VSIR_OP_TEXKILL:
            return true;

        case VSIR_OP_INVALID:
        case VSIR_OP_COUNT:
            break;
    }

    vkd3d_unreachable();
}

static enum vkd3d_result vsir_program_dce(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct vkd3d_shader_instruction *ins;
    struct liveness_tracker tracker;
    enum vkd3d_result ret;
    unsigned int i;

    if ((ret = track_liveness(program, &tracker,
            vkd3d_shader_source_type_is_sm6(ctx->compile_info->source_type))))
        return ret;

    for (ins = vsir_program_iterator_head(&it), i = 0; ins; ins = vsir_program_iterator_next(&it), ++i)
    {
        unsigned int used_dst_count = 0;

        /* FIXME: IMM_ATOMIC_* can still be effectively DCE'd by turning them
         * into non-immediate ATOMIC_* instructions. */
        if (vsir_instruction_has_side_effects(ins))
            continue;

        for (unsigned int j = 0; j < ins->dst_count; ++j)
        {
            struct vsir_dst_operand *dst = &ins->dst[j];

            if (dst->reg.type == VSIR_REGISTER_SSA && !tracker.ssa_regs[dst->reg.idx[0].offset].last_read)
            {
                vsir_dst_operand_init_null(dst);
                ctx->progress = true;
            }
            else if (dst->reg.type == VSIR_REGISTER_TEMP
                    && tracker.temp_regs[dst->reg.idx[0].offset].last_read <= i
                    && !(program->shader_version.major == 1 && dst->reg.idx[0].offset == 0))
            {
                vsir_dst_operand_init_null(dst);
                ctx->progress = true;
            }
            else if (dst->reg.type != VSIR_REGISTER_NULL)
            {
                ++used_dst_count;
            }
        }

        if (!used_dst_count)
            vkd3d_shader_instruction_make_nop(ins);
    }

    liveness_tracker_cleanup(&tracker);
    return VKD3D_OK;
}

/*
 * This pass attempts to reduce redundant MOVs (copies) by combining them with
 * adjacent instructions. The resulting MOVs will subsequently be removed by
 * DCE if no longer used.
 *
 * We attempt to combine two instructions, not necessarily consecutive,
 * of the form
 *
 *      mov aaa.bbb, ccc
 *      XXX ..., aaa.ddd
 *
 * into
 *
 *      XXX ..., ccc
 *
 * There are many constraints, including:
 *
 *  - The ddd components of aaa must not have been modified between the
 *    two instructions.
 *    Currently, only SSA is supported, so this is trivial.
 *
 *  - The relevant components of ccc must not have been modified between the
 *    two instructions.
 *    Currently, we require ccc to be a read-only register, so this is trivial.
 *
 *  - ddd must be a subset of bbb. This is again trivial for SSA.
 */

struct vsir_copy_propagation_state
{
    /* The sources for each SSA register, if it was written by a
     * MOV instruction, or NULL if not.
     *
     * We do not add or remove instructions in this pass, only modifying their
     * content, so these pointers are safe to store.
     */
    const struct vkd3d_shader_instruction **ssa_sources;
};

static bool is_read_only(const struct vsir_program *program, enum vsir_register_type type)
{
    switch (type)
    {
        case VSIR_REGISTER_ADDR:
        case VSIR_REGISTER_IDXTEMP:
        case VSIR_REGISTER_LOOP:
        case VSIR_REGISTER_TEMP:
        case VSIR_REGISTER_TEMPFLOAT16:
            return false;

        case VSIR_REGISTER_TEXTURE:
            return vkd3d_shader_ver_ge(&program->shader_version, 1, 4);

        /* Not applicable since they're not numeric or can't be sources. */
        case VSIR_REGISTER_ATTROUT:
        case VSIR_REGISTER_COLOROUT:
        case VSIR_REGISTER_DEPTHOUT:
        case VSIR_REGISTER_DEPTHOUTGE:
        case VSIR_REGISTER_DEPTHOUTLE:
        case VSIR_REGISTER_FUNCTIONBODY:
        case VSIR_REGISTER_FUNCTIONPOINTER:
        case VSIR_REGISTER_GROUPSHAREDMEM:
        case VSIR_REGISTER_INVALID:
        case VSIR_REGISTER_LABEL:
        case VSIR_REGISTER_NULL:
        case VSIR_REGISTER_OUTPUT:
        case VSIR_REGISTER_OUTSTENCILREF:
        case VSIR_REGISTER_OUT_POINT_SIZE:
        case VSIR_REGISTER_PREDICATE:
        case VSIR_REGISTER_RASTERIZER:
        case VSIR_REGISTER_RASTOUT:
        case VSIR_REGISTER_STREAM:
        case VSIR_REGISTER_TEXCRDOUT:
        case VSIR_REGISTER_TYPE_COUNT:
        case VSIR_REGISTER_UAV:
            return false;

        case VSIR_REGISTER_COMBINED_SAMPLER:
        case VSIR_REGISTER_CONST:
        case VSIR_REGISTER_CONSTBOOL:
        case VSIR_REGISTER_CONSTBUFFER:
        case VSIR_REGISTER_CONSTINT:
        case VSIR_REGISTER_COVERAGE:
        case VSIR_REGISTER_FORKINSTID:
        case VSIR_REGISTER_GSINSTID:
        case VSIR_REGISTER_IMMCONST:
        case VSIR_REGISTER_IMMCONST64:
        case VSIR_REGISTER_IMMCONSTBUFFER:
        case VSIR_REGISTER_INCONTROLPOINT:
        case VSIR_REGISTER_INPUT:
        case VSIR_REGISTER_JOININSTID:
        case VSIR_REGISTER_LOCALTHREADID:
        case VSIR_REGISTER_LOCALTHREADINDEX:
        case VSIR_REGISTER_MISCTYPE:
        case VSIR_REGISTER_OUTCONTROLPOINT:
        case VSIR_REGISTER_OUTPOINTID:
        case VSIR_REGISTER_PARAMETER:
        case VSIR_REGISTER_PATCHCONST:
        case VSIR_REGISTER_POINT_COORD:
        case VSIR_REGISTER_PRIMID:
        case VSIR_REGISTER_RESOURCE:
        case VSIR_REGISTER_SAMPLEMASK:
        case VSIR_REGISTER_SAMPLER:
        case VSIR_REGISTER_SSA:
        case VSIR_REGISTER_TESSCOORD:
        case VSIR_REGISTER_THREADGROUPID:
        case VSIR_REGISTER_THREADID:
        case VSIR_REGISTER_UNDEF:
        case VSIR_REGISTER_WAVELANECOUNT:
        case VSIR_REGISTER_WAVELANEINDEX:
            return true;
    }

    vkd3d_unreachable();
}

static bool can_propagate_ssa_source(const struct vsir_program *program, const struct vkd3d_shader_instruction *ins)
{
    enum vsir_data_type dst_data_type, src_data_type;

    if (ins->opcode != VSIR_OP_MOV)
        return false;
    /* TODO: Propagate copies for other register types. */
    if (ins->dst[0].reg.type != VSIR_REGISTER_SSA)
        return false;
    if (ins->dst[0].modifiers || ins->dst[0].shift)
        return false;

    dst_data_type = ins->dst[0].reg.data_type;
    src_data_type = ins->src[0].reg.data_type;
    if (data_type_is_64_bit(dst_data_type) != data_type_is_64_bit(src_data_type))
        return false;

    /* TODO: We can perform copy-prop for read-write register types, but we
     * have to be sure that the register wasn't modified between the two
     * instructions. */
    if (!is_read_only(program, ins->src[0].reg.type))
        return false;
    for (unsigned int k = 0; k < ins->src[0].reg.idx_count; ++k)
    {
        if (ins->src[0].reg.idx[k].rel_addr && !is_read_only(program, ins->src[0].reg.idx[k].rel_addr->reg.type))
            return false;
    }

    /* Don't bother with other source modifiers for now; the HLSL compiler
     * doesn't emit them. */
    switch (ins->src[0].modifiers)
    {
        case VKD3DSPSM_ABS:
        case VKD3DSPSM_ABSNEG:
        case VKD3DSPSM_NEG:
        case VKD3DSPSM_NONE:
            break;

        default:
            return false;
    }
    return true;
}

static bool vsir_program_copy_propagate_relative_addresses(struct vsir_copy_propagation_state *state,
        struct vsir_operand *reg)
{
    bool progress = false;

    for (unsigned int i = 0; i < reg->idx_count; ++i)
    {
        const struct vsir_src_operand *rel_addr = reg->idx[i].rel_addr;
        const struct vkd3d_shader_instruction *mov;

        if (!rel_addr || rel_addr->reg.type != VSIR_REGISTER_SSA)
            continue;

        if ((mov = state->ssa_sources[rel_addr->reg.idx[0].offset])
                && vsir_rel_addr_reg_type_is_valid(mov->src[0].reg.type))
        {
            *reg->idx[i].rel_addr = mov->src[0];
            TRACE("Propagating write to sr%u into relative address.\n", mov->src[0].reg.idx[0].offset);
            progress = true;
        }
    }

    return progress;
}

static enum vkd3d_result vsir_program_copy_propagation(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct vsir_copy_propagation_state state = {0};
    struct vkd3d_shader_instruction *ins;

    if (!(state.ssa_sources = vkd3d_calloc(program->ssa_count, sizeof(*state.ssa_sources))))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        for (unsigned int j = 0; j < ins->src_count; ++j)
        {
            struct vsir_src_operand *src = &ins->src[j];
            const struct vkd3d_shader_instruction *mov;
            const struct vsir_src_operand *mov_src;
            enum vsir_data_type data_type;
            uint32_t new_swizzle = 0;

            ctx->progress |= vsir_program_copy_propagate_relative_addresses(&state, &src->reg);

            if (src->reg.type != VSIR_REGISTER_SSA)
                continue;
            if (data_type_is_64_bit(src->reg.data_type))
                continue;
            if (!(mov = state.ssa_sources[src->reg.idx[0].offset]))
                continue;
            mov_src = &mov->src[0];
            data_type = src->reg.data_type;

            TRACE("Propagating write to sr%u into %s instruction.\n",
                    src->reg.idx[0].offset, vsir_opcode_get_name(ins->opcode, "<unknown>"));

            src->reg = mov_src->reg;
            src->reg.data_type = data_type;

            if (!vsir_operand_clone_indirect_indices(&src->reg, program))
            {
                vkd3d_free(state.ssa_sources);
                return VKD3D_ERROR_OUT_OF_MEMORY;
            }

            for (unsigned int k = 0; k < 4; ++k)
            {
                unsigned int s = vsir_swizzle_get_component(src->swizzle, k);

                if (mov_src->reg.type == VSIR_REGISTER_IMMCONST)
                    src->reg.u.immconst_u32[k] = mov_src->reg.u.immconst_u32[s];
                else
                    vsir_swizzle_set_component(&new_swizzle, k, vsir_swizzle_get_component(mov_src->swizzle, s));
            }
            if (mov_src->reg.type != VSIR_REGISTER_IMMCONST)
                src->swizzle = new_swizzle;
            else if (mov_src->reg.dimension == VSIR_DIMENSION_VEC4)
                src->swizzle = VKD3D_SHADER_NO_SWIZZLE;
            else
                src->swizzle = VKD3D_SHADER_SWIZZLE(X, X, X, X);

            if (src->modifiers == VKD3DSPSM_NONE)
                src->modifiers = mov_src->modifiers;
            else if (src->modifiers == VKD3DSPSM_NEG && mov_src->modifiers == VKD3DSPSM_ABS)
                src->modifiers = VKD3DSPSM_ABSNEG;
            else if (src->modifiers == VKD3DSPSM_NEG && mov_src->modifiers == VKD3DSPSM_ABSNEG)
                src->modifiers = VKD3DSPSM_ABS;
            else if (src->modifiers == VKD3DSPSM_NEG && mov_src->modifiers == VKD3DSPSM_NEG)
                src->modifiers = VKD3DSPSM_NONE;
            /* Otherwise no change is necessary. */

            ctx->progress = true;
        }

        for (unsigned int j = 0; j < ins->dst_count; ++j)
            ctx->progress |= vsir_program_copy_propagate_relative_addresses(&state, &ins->dst[j].reg);

        if (can_propagate_ssa_source(program, ins))
            state.ssa_sources[ins->dst[0].reg.idx[0].offset] = ins;
    }

    vkd3d_free(state.ssa_sources);
    return VKD3D_OK;
}

/*
 * This pass is similar to vsir_program_copy_propagation(), but operating in
 * "reverse", hoisting output MOVs earlier by combining them with the
 * instruction where they're written.
 *
 * We attempt to combine two instructions, not necessarily consecutive,
 * of the form
 *
 *      XXX aaa.bbb, ...
 *      mov ccc.ddd, aaa
 *
 * into
 *
 *      XXX ccc.ddd, ...
 *
 * Note that ddd does not need to be a subset of bbb;
 * this pass should support temp registers written in pieces.
 * Currently only SSA is supported, so for now ddd will be a subset of bbb.
 *
 * The constraints we operate under are a bit different, and stricter:
 *
 *  - aaa.bbb cannot be written between the two instructions.
 *
 *  - aaa.bbb must only be read once. This is not a correctness constraint,
 *    but rather we prefer emitting a mov to duplicating any instruction that
 *    does real work. We will get rid of the write to aaa.bbb entirely.
 *
 *  - Only write-only output registers are supported. While this pass may be
 *    legal on temps, it's not clear that it will provide any utility there;
 *    temp copies should already be deleted by regular HLSL or vsir copy prop.
 *
 *  - The two instructions must exist in the same control flow. We must write
 *    an output in exactly the same conditions.
 */
struct vsir_output_copy_hoisting_state
{
    struct vsir_output_copy_hoisting_reg
    {
        struct vkd3d_shader_instruction *source;
        unsigned int source_dst_index; /* Which dst of 'source' writes this variable. */
        struct vkd3d_shader_instruction *mov;
        /* Two instructions A and B are in the same control flow if:
         *  (1) they have the same depth;
         *  (2) the CF depth never decreases below A's depth between A and B.
         * The depth of A (source) is tracked in 'source_depth'.
         * Condition (2) should be impossible for SSAs. */
        uint32_t source_depth;
        bool invalid;
        bool read_once;
    } *ssas;

    unsigned int depth;
};

static bool is_write_only(enum vsir_register_type type)
{
    switch (type)
    {
        case VSIR_REGISTER_ADDR:
        case VSIR_REGISTER_IDXTEMP:
        case VSIR_REGISTER_LOOP:
        case VSIR_REGISTER_TEMP:
        case VSIR_REGISTER_TEMPFLOAT16:
        case VSIR_REGISTER_TEXTURE:
            return false;

        /* Not applicable since they're not numeric or can't be destinations. */
        case VSIR_REGISTER_COMBINED_SAMPLER:
        case VSIR_REGISTER_CONST:
        case VSIR_REGISTER_CONSTBOOL:
        case VSIR_REGISTER_CONSTBUFFER:
        case VSIR_REGISTER_CONSTINT:
        case VSIR_REGISTER_COVERAGE:
        case VSIR_REGISTER_FORKINSTID:
        case VSIR_REGISTER_FUNCTIONBODY:
        case VSIR_REGISTER_FUNCTIONPOINTER:
        case VSIR_REGISTER_GROUPSHAREDMEM:
        case VSIR_REGISTER_GSINSTID:
        case VSIR_REGISTER_IMMCONST64:
        case VSIR_REGISTER_IMMCONST:
        case VSIR_REGISTER_IMMCONSTBUFFER:
        case VSIR_REGISTER_INCONTROLPOINT:
        case VSIR_REGISTER_INPUT:
        case VSIR_REGISTER_INVALID:
        case VSIR_REGISTER_JOININSTID:
        case VSIR_REGISTER_LABEL:
        case VSIR_REGISTER_LOCALTHREADID:
        case VSIR_REGISTER_LOCALTHREADINDEX:
        case VSIR_REGISTER_MISCTYPE:
        case VSIR_REGISTER_NULL:
        case VSIR_REGISTER_OUTCONTROLPOINT:
        case VSIR_REGISTER_OUTPOINTID:
        case VSIR_REGISTER_PARAMETER:
        case VSIR_REGISTER_PATCHCONST:
        case VSIR_REGISTER_POINT_COORD:
        case VSIR_REGISTER_PREDICATE:
        case VSIR_REGISTER_PRIMID:
        case VSIR_REGISTER_RASTERIZER:
        case VSIR_REGISTER_RESOURCE:
        case VSIR_REGISTER_SAMPLEMASK:
        case VSIR_REGISTER_SAMPLER:
        case VSIR_REGISTER_SSA:
        case VSIR_REGISTER_STREAM:
        case VSIR_REGISTER_TESSCOORD:
        case VSIR_REGISTER_THREADGROUPID:
        case VSIR_REGISTER_THREADID:
        case VSIR_REGISTER_TYPE_COUNT:
        case VSIR_REGISTER_UAV:
        case VSIR_REGISTER_UNDEF:
        case VSIR_REGISTER_WAVELANECOUNT:
        case VSIR_REGISTER_WAVELANEINDEX:
            return false;

        case VSIR_REGISTER_ATTROUT:
        case VSIR_REGISTER_COLOROUT:
        case VSIR_REGISTER_DEPTHOUT:
        case VSIR_REGISTER_DEPTHOUTGE:
        case VSIR_REGISTER_DEPTHOUTLE:
        case VSIR_REGISTER_OUTPUT:
        case VSIR_REGISTER_OUTSTENCILREF:
        case VSIR_REGISTER_OUT_POINT_SIZE:
        case VSIR_REGISTER_RASTOUT:
        case VSIR_REGISTER_TEXCRDOUT:
            return true;
    }

    vkd3d_unreachable();
}

static bool is_identity_swizzle(uint32_t swizzle, uint32_t write_mask)
{
    for (unsigned int i = 0; i < VKD3D_VEC4_SIZE; ++i)
    {
        if (bitmap_is_set(&write_mask, i) && vsir_swizzle_get_component(swizzle, i) != i)
            return false;
    }

    return true;
}

static void vsir_program_output_copy_hoisting_record_read(
        const struct vsir_output_copy_hoisting_state *state, const struct vsir_src_operand *src)
{
    struct vsir_output_copy_hoisting_reg *reg;

    if (src->reg.type != VSIR_REGISTER_SSA)
        return;
    reg = &state->ssas[src->reg.idx[0].offset];
    if (!reg->read_once)
        reg->read_once = true;
    else
        reg->invalid = true;
}

static void vsir_program_output_copy_hoisting_record_mov(
        const struct vsir_output_copy_hoisting_state *state, struct vkd3d_shader_instruction *ins)
{
    const struct vsir_src_operand *src = &ins->src[0];
    const struct vsir_dst_operand *dst = &ins->dst[0];
    struct vsir_output_copy_hoisting_reg *reg;

    if (src->reg.type != VSIR_REGISTER_SSA)
        return;
    if (!is_write_only(dst->reg.type))
        return;
    if (src->modifiers || (dst->modifiers & ~VKD3DSPDM_SATURATE)
            || dst->shift || data_type_is_64_bit(src->reg.data_type))
        return;
    for (unsigned int i = 0; i < dst->reg.idx_count; ++i)
    {
        if (dst->reg.idx[i].rel_addr)
            return;
    }
    /* We can sometimes mess with the swizzle in 'source', but for now don't. */
    if (dst->reg.dimension == VSIR_DIMENSION_VEC4 && !is_identity_swizzle(src->swizzle, dst->write_mask))
        return;
    else if (dst->reg.dimension == VSIR_DIMENSION_SCALAR
            && vsir_swizzle_get_component(src->swizzle, 0) != VKD3D_SHADER_SWIZZLE_X)
        return;

    reg = &state->ssas[src->reg.idx[0].offset];
    if (reg->invalid)
        return;
    if (reg->mov || reg->source_depth != state->depth)
    {
        reg->invalid = true;
        return;
    }
    reg->mov = ins;
}

static enum vkd3d_result vsir_program_output_copy_hoisting(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct vsir_output_copy_hoisting_state state = {0};
    struct vkd3d_shader_instruction *ins;

    if (!(state.ssas = vkd3d_calloc(program->ssa_count, sizeof(*state.ssas))))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        for (unsigned int j = 0; j < ins->src_count; ++j)
        {
            vsir_program_output_copy_hoisting_record_read(&state, &ins->src[j]);

            for (unsigned int k = 0; k < ins->src[j].reg.idx_count; ++k)
            {
                if (ins->src[j].reg.idx[k].rel_addr)
                    vsir_program_output_copy_hoisting_record_read(&state, ins->src[j].reg.idx[k].rel_addr);
            }
        }

        for (unsigned int j = 0; j < ins->dst_count; ++j)
        {
            for (unsigned int k = 0; k < ins->dst[j].reg.idx_count; ++k)
            {
                if (ins->dst[j].reg.idx[k].rel_addr)
                    vsir_program_output_copy_hoisting_record_read(&state, ins->dst[j].reg.idx[k].rel_addr);
            }
        }

        switch (ins->opcode)
        {
            case VSIR_OP_IF:
            case VSIR_OP_IFC:
            case VSIR_OP_LOOP:
            case VSIR_OP_SWITCH:
                ++state.depth;
                break;

            case VSIR_OP_ENDIF:
            case VSIR_OP_ENDLOOP:
            case VSIR_OP_ENDSWITCH:
                --state.depth;
                break;

            case VSIR_OP_MOV:
                vsir_program_output_copy_hoisting_record_mov(&state, ins);
                break;

            default:
                break;
        }

        for (unsigned int j = 0; j < ins->dst_count; ++j)
        {
            const struct vsir_dst_operand *dst = &ins->dst[j];
            struct vsir_output_copy_hoisting_reg *reg;

            if (dst->reg.type != VSIR_REGISTER_SSA)
                continue;
            reg = &state.ssas[dst->reg.idx[0].offset];

            /* This is an SSA; it should not have been written already. */
            VKD3D_ASSERT(!reg->source);
            reg->source = ins;
            reg->source_dst_index = j;
            reg->source_depth = state.depth;
        }
    }

    for (unsigned int i = 0; i < program->ssa_count; ++i)
    {
        struct vsir_output_copy_hoisting_reg *reg = &state.ssas[i];
        struct vsir_dst_operand *source_dst;
        enum vsir_data_type orig_data_type;

        if (reg->invalid || !reg->mov)
            continue;

        TRACE("Hoisting 'mov %s%u, sr%u' to %s instruction.\n",
                vsir_register_type_get_name(reg->mov->dst[0].reg.type, "<unknown>"),
                reg->mov->dst[0].reg.idx[0].offset,
                reg->mov->src[0].reg.idx[0].offset,
                vsir_opcode_get_name(reg->source->opcode, "<unknown>"));

        source_dst = &reg->source->dst[reg->source_dst_index];
        orig_data_type = source_dst->reg.data_type;
        source_dst->reg = reg->mov->dst[0].reg;
        source_dst->reg.data_type = orig_data_type;
        source_dst->write_mask = reg->mov->dst[0].write_mask;
        /* We validate that the modifiers must only be SATURATE, which is idempotent. */
        source_dst->modifiers |= reg->mov->dst[0].modifiers;
        vkd3d_shader_instruction_make_nop(reg->mov);
        ctx->progress = true;
    }

    vkd3d_free(state.ssas);
    return VKD3D_OK;
}

static bool vsir_operand_has_rel_addr(const struct vsir_operand *reg)
{
    for (unsigned int i = 0; i < reg->idx_count; ++i)
    {
        if (reg->idx[i].rel_addr)
            return true;
    }
    return false;
}

static bool vsir_instruction_is_pure(const struct vsir_program *program, const struct vkd3d_shader_instruction *ins)
{
    if (vsir_instruction_has_side_effects(ins))
        return false;

    for (unsigned int i = 0; i < ins->src_count; ++i)
    {
        const struct vsir_operand *reg = &ins->src[i].reg;

        if (!is_read_only(program, reg->type))
            return false;
        if (vsir_operand_has_rel_addr(reg))
            return false;

    }

    for (unsigned int i = 0; i < ins->dst_count; ++i)
    {
        if (vsir_operand_has_rel_addr(&ins->dst[i].reg))
            return false;
    }

    return true;
}

static bool vsir_op_is_commutative(enum vkd3d_shader_opcode opcode)
{
    switch (opcode)
    {
        case VSIR_OP_AND:
        case VSIR_OP_EQO:
        case VSIR_OP_EQU:
        case VSIR_OP_IADD:
        case VSIR_OP_IEQ:
        case VSIR_OP_IMAX:
        case VSIR_OP_IMIN:
        case VSIR_OP_IMUL:
        case VSIR_OP_INE:
        case VSIR_OP_MAX:
        case VSIR_OP_MIN:
        case VSIR_OP_NEO:
        case VSIR_OP_NEU:
        case VSIR_OP_OR:
        case VSIR_OP_UMAX:
        case VSIR_OP_UMIN:
        case VSIR_OP_XOR:
            return true;

        default:
            return false;
    }
}

struct vsir_cse_expr
{
    struct rb_entry entry;

    struct vkd3d_shader_instruction ins;
    unsigned int ins_index;
};

static int vsir_register_index_compare(const struct vsir_register_index *a, const struct vsir_register_index *b)
{
    int ret;

    if ((ret = vkd3d_ptr_compare(a->rel_addr, b->rel_addr)))
        return ret;
    if ((ret = vkd3d_u32_compare(a->offset, b->offset)))
        return ret;
    return vkd3d_u32_compare(!!a->is_in_bounds, !!b->is_in_bounds);
}

static int vsir_operand_compare(const struct vsir_operand *a, const struct vsir_operand *b)
{
    int ret;

    if ((ret = vkd3d_u32_compare(a->type, b->type)))
        return ret;
    if ((ret = vkd3d_u32_compare(a->precision, b->precision)))
        return ret;
    if ((ret = vkd3d_u32_compare(!!a->non_uniform, !!b->non_uniform)))
        return ret;
    if ((ret = vkd3d_u32_compare(a->data_type, b->data_type)))
        return ret;
    if ((ret = vkd3d_u32_compare(a->idx_count, b->idx_count)))
        return ret;
    for (unsigned int i = 0; i < a->idx_count; ++i)
    {
        if ((ret = vsir_register_index_compare(&a->idx[i], &b->idx[i])))
            return ret;
    }
    if ((ret = vkd3d_u32_compare(a->dimension, b->dimension)))
        return ret;
    if ((ret = vkd3d_u32_compare(a->alignment, b->alignment)))
        return ret;

    if (a->type == VSIR_REGISTER_IMMCONST)
    {
        unsigned int count;

        VKD3D_ASSERT(a->dimension == VSIR_DIMENSION_SCALAR || a->dimension == VSIR_DIMENSION_VEC4);
        count = a->dimension == VSIR_DIMENSION_VEC4 ? 4 : 1;

        return memcmp(a->u.immconst_u32, b->u.immconst_u32, sizeof(a->u.immconst_u32[0]) * count);
    }
    else if (a->type == VSIR_REGISTER_IMMCONST64)
    {
        unsigned int count;

        VKD3D_ASSERT(a->dimension == VSIR_DIMENSION_SCALAR || a->dimension == VSIR_DIMENSION_VEC4);
        count = a->dimension == VSIR_DIMENSION_VEC4 ? 2 : 1;

        return memcmp(a->u.immconst_u64, b->u.immconst_u64, sizeof(a->u.immconst_u64[0]) * count);
    }

    return 0;
}

static int vsir_src_operand_compare(const struct vsir_src_operand *a, const struct vsir_src_operand *b)
{
    int ret;

    if ((ret = vkd3d_u32_compare(a->swizzle, b->swizzle)))
        return ret;
    if ((ret = vkd3d_u32_compare(a->modifiers, b->modifiers)))
        return ret;
    return vsir_operand_compare(&a->reg, &b->reg);
}

static int vsir_cse_expr_key_compare(const void *key, const struct rb_entry *e)
{
    const struct vkd3d_shader_instruction *a = &((struct vsir_cse_expr *)key)->ins;
    const struct vkd3d_shader_instruction *b = &RB_ENTRY_VALUE(e, struct vsir_cse_expr, entry)->ins;
    int ret;

    if ((ret = vkd3d_u32_compare(a->opcode, b->opcode)))
        return ret;
    if ((ret = vkd3d_u32_compare(a->flags, b->flags)))
        return ret;
    if ((ret = vkd3d_u32_compare(a->dst->write_mask, b->dst->write_mask)))
        return ret;
    if ((ret = vkd3d_u32_compare(a->dst->modifiers, b->dst->modifiers)))
        return ret;
    if ((ret = vkd3d_u32_compare(a->dst->shift, b->dst->shift)))
        return ret;

    VKD3D_ASSERT(a->src_count == b->src_count);
    for (unsigned int i = 0; i < a->src_count; ++i)
    {
        if ((ret = vsir_src_operand_compare(&a->src[i], &b->src[i])))
            return ret;
    }

    if ((ret = vkd3d_u32_compare(a->texel_offset.u, b->texel_offset.u)))
        return ret;
    if ((ret = vkd3d_u32_compare(a->texel_offset.v, b->texel_offset.v)))
        return ret;
    if ((ret = vkd3d_u32_compare(a->texel_offset.w, b->texel_offset.w)))
        return ret;
    if ((ret = vkd3d_u32_compare(a->resource_type, b->resource_type)))
        return ret;
    if ((ret = vkd3d_u32_compare(a->resource_stride, b->resource_stride)))
        return ret;
    return memcmp(a->resource_data_type, b->resource_data_type, sizeof(a->resource_data_type));
}

static void vsir_cse_expr_destroy(struct vsir_cse_expr *expr)
{
    vkd3d_free(expr->ins.src);
    vkd3d_free(expr);
}

static struct vsir_cse_expr *vsir_cse_make_expr(const struct vkd3d_shader_instruction *ins, unsigned int ins_index)
{
    struct vsir_cse_expr *expr;

    if (!(expr = vkd3d_calloc(sizeof(*expr), 1)))
        return NULL;

    expr->ins.opcode = ins->opcode;
    expr->ins.flags = ins->flags;

    VKD3D_ASSERT(ins->dst_count == 1);
    expr->ins.dst_count = 1;
    expr->ins.dst = ins->dst;

    expr->ins.src_count = ins->src_count;

    if (!(expr->ins.src = vkd3d_malloc(sizeof(*expr->ins.src) * ins->src_count)))
    {
        vkd3d_free(expr);
        return NULL;
    }

    if (vsir_op_is_commutative(ins->opcode))
    {
        /* Normalize operand order for commutative operations. */
        if (vsir_src_operand_compare(&ins->src[0], &ins->src[1]) <= 0)
        {
            expr->ins.src[0] = ins->src[0];
            expr->ins.src[1] = ins->src[1];
        }
        else
        {
            expr->ins.src[0] = ins->src[1];
            expr->ins.src[1] = ins->src[0];
        }
    }
    else
    {
        memcpy(expr->ins.src, ins->src, expr->ins.src_count * sizeof(expr->ins.src[0]));
    }

    expr->ins.texel_offset = ins->texel_offset;

    expr->ins.resource_type = ins->resource_type;
    expr->ins.resource_stride = ins->resource_stride;
    memcpy(expr->ins.resource_data_type, ins->resource_data_type, sizeof(expr->ins.resource_data_type));

    expr->ins_index = ins_index;

    return expr;
}

struct vsir_cse_state
{
    struct rb_tree *expr_tables;
    size_t capacity;
    unsigned int depth;
};

static void vsir_cse_free_expr(struct rb_entry *e, void *context)
{
    struct vsir_cse_expr *expr = RB_ENTRY_VALUE(e, struct vsir_cse_expr, entry);

    vsir_cse_expr_destroy(expr);
}

static struct vsir_cse_expr *vsir_cse_find_expr(struct vsir_cse_state *state, const struct vsir_cse_expr *key)
{
    for (int i = state->depth; i >= 0; --i)
    {
        struct rb_entry *entry = rb_get(&state->expr_tables[i], key);

        if (entry)
            return RB_ENTRY_VALUE(entry, struct vsir_cse_expr, entry);
    }
    return NULL;
}

static enum vkd3d_result vsir_program_cse(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct vkd3d_shader_instruction *ins;
    struct vsir_cse_state state = {0};
    unsigned int ins_idx;

    if (!vkd3d_array_reserve((void **)&state.expr_tables, &state.capacity, 1, sizeof(*state.expr_tables)))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    rb_init(state.expr_tables, vsir_cse_expr_key_compare);

    for (ins = vsir_program_iterator_head(&it), ins_idx = 0; ins; ins = vsir_program_iterator_next(&it), ++ins_idx)
    {
        struct vsir_cse_expr *expr, *prev_expr;

        switch (ins->opcode)
        {
            case VSIR_OP_IF:
            case VSIR_OP_IFC:
            case VSIR_OP_LOOP:
            case VSIR_OP_SWITCH:
                ++state.depth;
                if (!vkd3d_array_reserve((void **)&state.expr_tables, &state.capacity,
                        state.depth + 1, sizeof(*state.expr_tables)))
                    return VKD3D_ERROR_OUT_OF_MEMORY;
                rb_init(&state.expr_tables[state.depth], vsir_cse_expr_key_compare);
                continue;

            case VSIR_OP_ENDIF:
            case VSIR_OP_ENDLOOP:
            case VSIR_OP_ENDSWITCH:
                rb_destroy(&state.expr_tables[state.depth], vsir_cse_free_expr, NULL);
                --state.depth;
                continue;

            case VSIR_OP_ELSE:
            case VSIR_OP_CASE:
            case VSIR_OP_DEFAULT:
            case VSIR_OP_HS_CONTROL_POINT_PHASE:
            case VSIR_OP_HS_FORK_PHASE:
            case VSIR_OP_HS_JOIN_PHASE:
                rb_destroy(&state.expr_tables[state.depth], vsir_cse_free_expr, NULL);
                rb_init(&state.expr_tables[state.depth], vsir_cse_expr_key_compare);
                continue;

            case VSIR_OP_MOV:
                continue;

            default:
                break;
        }

        if (ins->dst_count != 1)
            continue;
        if (!ins->src_count)
            continue;
        if (!vsir_instruction_is_pure(program, ins))
            continue;

        if (!(expr = vsir_cse_make_expr(ins, ins_idx)))
            return VKD3D_ERROR_OUT_OF_MEMORY;

        if ((prev_expr = vsir_cse_find_expr(&state, expr)))
        {
            struct vkd3d_shader_instruction *mov;

            vsir_cse_expr_destroy(expr);

            /* Replace the current instruction with a MOV from the existing SSA. */
            if (!vsir_program_iterator_insert_after(&it, 1))
                return VKD3D_ERROR_OUT_OF_MEMORY;
            ins = vsir_program_iterator_current(&it);
            mov = vsir_program_iterator_next(&it);

            if (!(vsir_instruction_init_with_params(program, mov, &ins->location, VSIR_OP_MOV, 1, 1)))
                return VKD3D_ERROR_OUT_OF_MEMORY;

            mov->dst[0] = ins->dst[0];

            VKD3D_ASSERT(prev_expr->ins.dst->reg.type == VSIR_REGISTER_SSA);
            vsir_src_operand_init_ssa(&mov->src[0], prev_expr->ins.dst->reg.idx[0].offset,
                prev_expr->ins.dst->reg.data_type, prev_expr->ins.dst->reg.dimension);
            mov->src[0].swizzle = vsir_swizzle_from_writemask(prev_expr->ins.dst->write_mask);

            vkd3d_shader_instruction_make_nop(ins);
            ctx->progress = true;

            TRACE("Replaced @%u with a mov from @%u.\n", ins_idx, prev_expr->ins_index);
        }
        else if (ins->dst[0].reg.type == VSIR_REGISTER_SSA)
        {
            if (rb_put(&state.expr_tables[state.depth], expr, &expr->entry) == -1)
            {
                vsir_cse_expr_destroy(expr);
                return VKD3D_ERROR_OUT_OF_MEMORY;
            }
        }
        else
        {
            vsir_cse_expr_destroy(expr);
        }
    }

    VKD3D_ASSERT(state.depth == 0);
    rb_destroy(&state.expr_tables[0], vsir_cse_free_expr, NULL);
    vkd3d_free(state.expr_tables);

    return VKD3D_OK;
}

/* WINESKIN */
static bool vsir_register_index_equal(const struct vsir_register_index *a, const struct vsir_register_index *b)
{
    if (a->offset != b->offset || !a->rel_addr != !b->rel_addr)
        return false;
    if (!a->rel_addr)
        return true;

    return a->rel_addr->reg.type == VSIR_REGISTER_SSA && b->rel_addr->reg.type == VSIR_REGISTER_SSA
            && a->rel_addr->reg.idx[0].offset == b->rel_addr->reg.idx[0].offset
            && a->rel_addr->reg.dimension == b->rel_addr->reg.dimension
            && vsir_swizzle_get_component(a->rel_addr->swizzle, 0)
            == vsir_swizzle_get_component(b->rel_addr->swizzle, 0)
            && a->rel_addr->modifiers == b->rel_addr->modifiers;
}

/* WINESKIN: whether two sources are components of one register, which nothing writes after its definition. */
static bool vsir_src_operands_share_register(const struct vsir_program *program,
        const struct vsir_src_operand *a, const struct vsir_src_operand *b)
{
    if (a->reg.type != b->reg.type || a->reg.idx_count != b->reg.idx_count || a->reg.dimension != b->reg.dimension
            || a->modifiers != b->modifiers || a->reg.non_uniform != b->reg.non_uniform
            || a->reg.precision != b->reg.precision || !is_read_only(program, a->reg.type)
            || data_type_is_64_bit(a->reg.data_type) || data_type_is_64_bit(b->reg.data_type))
        return false;
    /* Every constant is a component of a vector of constants. */
    if (a->reg.type == VSIR_REGISTER_IMMCONST)
        return true;
    if (a->reg.dimension != VSIR_DIMENSION_VEC4 || a->reg.type == VSIR_REGISTER_IMMCONST64)
        return false;

    for (unsigned int i = 0; i < a->reg.idx_count; ++i)
    {
        if (!vsir_register_index_equal(&a->reg.idx[i], &b->reg.idx[i]))
            return false;
    }

    return true;
}

struct vsir_vector_temp
{
    struct vkd3d_shader_instruction *movs[VKD3D_VEC4_SIZE];
    unsigned int segment;
    unsigned int ssa_idx;
    uint32_t write_mask;
    bool read;
    bool invalid;
    bool joined;
};

static void vsir_vector_temps_track_reads(struct vsir_vector_temp *temps,
        const struct vsir_operand *reg, unsigned int segment)
{
    for (unsigned int i = 0; i < reg->idx_count; ++i)
    {
        if (reg->idx[i].rel_addr)
            vsir_vector_temps_track_reads(temps, &reg->idx[i].rel_addr->reg, segment);
    }

    if (reg->type == VSIR_REGISTER_TEMP)
    {
        struct vsir_vector_temp *temp = &temps[reg->idx[0].offset];

        temp->read = true;
        if (!temp->write_mask || temp->segment != segment || reg->dimension != VSIR_DIMENSION_VEC4)
            temp->invalid = true;
    }
}

static void vsir_vector_temps_replace(const struct vsir_vector_temp *temps, struct vsir_src_operand *src)
{
    const struct vsir_vector_temp *temp;

    for (unsigned int i = 0; i < src->reg.idx_count; ++i)
    {
        if (src->reg.idx[i].rel_addr)
            vsir_vector_temps_replace(temps, src->reg.idx[i].rel_addr);
    }

    if (src->reg.type != VSIR_REGISTER_TEMP || !(temp = &temps[src->reg.idx[0].offset])->joined)
        return;

    src->reg.type = VSIR_REGISTER_SSA;
    src->reg.idx[0].offset = temp->ssa_idx;
    /* The components that aren't written have no value; the instruction doesn't use them. */
    for (unsigned int i = 0; i < VKD3D_VEC4_SIZE; ++i)
    {
        if (!(temp->write_mask & (1u << vsir_swizzle_get_component(src->swizzle, i))))
            vsir_swizzle_set_component(&src->swizzle, i, 0);
    }
}

/*
 * WINESKIN: This pass joins
 *
 *      mov rN.x, aaa.b
 *      mov rN.y, aaa.c
 *      XXX ..., rN.xy
 *
 * into
 *
 *      mov srN.xy, aaa.bc
 *      XXX ..., srN.xy
 *
 * from where copy propagation takes it. DXIL has no vectors: its instructions take the components of a vector
 * one by one, and the parser puts them together in a temporary.
 *
 * It looks at temporaries whose components are each written once, by a MOV, in one stretch of instructions without
 * control flow that contains all reads, after the writes.
 */
static enum vkd3d_result vsir_program_join_vectors(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct vkd3d_shader_instruction *ins, *last;
    struct vsir_vector_temp *temps, *temp;
    unsigned int segment = 0, i, j;
    bool joined = false;

    if (!program->temp_count)
        return VKD3D_OK;
    if (!(temps = vkd3d_calloc(program->temp_count, sizeof(*temps))))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        if (vsir_opcode_is_control_flow(ins->opcode))
            ++segment;

        for (i = 0; i < ins->src_count; ++i)
            vsir_vector_temps_track_reads(temps, &ins->src[i].reg, segment);

        for (i = 0; i < ins->dst_count; ++i)
        {
            const struct vsir_dst_operand *dst = &ins->dst[i];

            for (j = 0; j < dst->reg.idx_count; ++j)
            {
                if (dst->reg.idx[j].rel_addr)
                    vsir_vector_temps_track_reads(temps, &dst->reg.idx[j].rel_addr->reg, segment);
            }
            if (dst->reg.type != VSIR_REGISTER_TEMP)
                continue;

            temp = &temps[dst->reg.idx[0].offset];
            if (!temp->write_mask)
                temp->segment = segment;
            if (ins->opcode != VSIR_OP_MOV || ins->predicate || dst->modifiers || dst->shift || temp->read
                    || temp->segment != segment || (temp->write_mask & dst->write_mask)
                    || vkd3d_popcount(dst->write_mask) != 1 || data_type_is_64_bit(dst->reg.data_type))
                temp->invalid = true;
            else
                temp->movs[vsir_write_mask_get_component_idx(dst->write_mask)] = ins;
            temp->write_mask |= dst->write_mask;
        }
    }

    for (i = 0; i < program->temp_count; ++i)
    {
        struct vsir_src_operand src;

        temp = &temps[i];
        /* The written components have to be the first ones, as an SSA register's are. */
        if (temp->invalid || !temp->read || !temp->movs[0] || (temp->write_mask & (temp->write_mask + 1)))
            continue;

        src = temp->movs[0]->src[0];
        for (j = 0, last = NULL; j < VKD3D_VEC4_SIZE && temp->movs[j]; ++j)
        {
            if (!vsir_src_operands_share_register(program, &src, &temp->movs[j]->src[0]))
                break;
            if (!last || temp->movs[j] > last)
                last = temp->movs[j];
        }
        if (j < vkd3d_popcount(temp->write_mask))
            continue;

        for (j = 0; j < VKD3D_VEC4_SIZE; ++j)
        {
            const struct vsir_src_operand *component = &temp->movs[temp->movs[j] ? j : 0]->src[0];
            unsigned int c = component->reg.dimension == VSIR_DIMENSION_VEC4
                    ? vsir_swizzle_get_component(component->swizzle, j) : 0;

            if (src.reg.type == VSIR_REGISTER_IMMCONST)
                src.reg.u.immconst_u32[j] = temp->movs[j] ? component->reg.u.immconst_u32[c] : 0;
            else
                vsir_swizzle_set_component(&src.swizzle, j, c);
        }
        if (src.reg.type == VSIR_REGISTER_IMMCONST)
        {
            src.reg.dimension = VSIR_DIMENSION_VEC4;
            src.swizzle = VKD3D_SHADER_NO_SWIZZLE;
        }

        temp->joined = joined = true;
        temp->ssa_idx = program->ssa_count++;
        for (j = 0; j < VKD3D_VEC4_SIZE; ++j)
        {
            if (temp->movs[j] && temp->movs[j] != last)
                vkd3d_shader_instruction_make_nop(temp->movs[j]);
        }
        last->src[0] = src;
        last->dst[0].reg.type = VSIR_REGISTER_SSA;
        last->dst[0].reg.idx[0].offset = temp->ssa_idx;
        last->dst[0].reg.dimension = VSIR_DIMENSION_VEC4;
        last->dst[0].write_mask = temp->write_mask;
    }

    if (joined)
    {
        for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
        {
            for (i = 0; i < ins->src_count; ++i)
                vsir_vector_temps_replace(temps, &ins->src[i]);
            for (i = 0; i < ins->dst_count; ++i)
            {
                for (j = 0; j < ins->dst[i].reg.idx_count; ++j)
                {
                    if (ins->dst[i].reg.idx[j].rel_addr)
                        vsir_vector_temps_replace(temps, ins->dst[i].reg.idx[j].rel_addr);
                }
            }
        }
        ctx->progress = true;
    }

    vkd3d_free(temps);
    return VKD3D_OK;
}

/* WINESKIN: instructions whose result depends on the neighbouring pixels' values of a source. */
static bool vsir_opcode_takes_derivatives(enum vkd3d_shader_opcode opcode)
{
    switch (opcode)
    {
        case VSIR_OP_DSX:
        case VSIR_OP_DSX_COARSE:
        case VSIR_OP_DSX_FINE:
        case VSIR_OP_DSY:
        case VSIR_OP_DSY_COARSE:
        case VSIR_OP_DSY_FINE:
        case VSIR_OP_LOD:
        case VSIR_OP_QUAD_READ_ACROSS_D:
        case VSIR_OP_QUAD_READ_ACROSS_X:
        case VSIR_OP_QUAD_READ_ACROSS_Y:
        case VSIR_OP_QUAD_READ_LANE_AT:
        case VSIR_OP_SAMPLE:
        case VSIR_OP_SAMPLE_B:
        case VSIR_OP_SAMPLE_B_CL_S:
        case VSIR_OP_SAMPLE_C:
        case VSIR_OP_SAMPLE_CL_S:
        case VSIR_OP_SAMPLE_C_CL_S:
            return true;

        default:
            return false;
    }
}

/*
 * WINESKIN: This pass moves instructions down to where their results are used,
 * when that keeps some paths through the program from executing them:
 *
 *  - into the one arm of a selection that contains all the uses;
 *
 *  - past a selection that can leave a loop or the program, as in
 *    "x = load(); if (done) break; use(x);".
 *
 * The compiler that makes DXIL loads all members of a structure at once, ahead
 * of the tests that decide whether most of them are needed.
 *
 * Only instructions that write nothing but SSA registers and have no side
 * effects move. There are these constraints:
 *
 *  - A source has to have the same value at the new place. SSA registers,
 *    constants, inputs and shader resources always do; a temporary does when
 *    nothing writes it between the two places. Those places are in the same
 *    iteration of every loop around them, so that the instructions between
 *    them in program order are all that can be executed between them.
 *    UAVs, groupshared memory and indexable temporaries are left alone.
 *
 *  - An instruction never moves into a loop, where it would be executed more
 *    often.
 *
 *  - Instructions that take derivatives don't move, and neither do those whose
 *    results they read: a pixel that skips the new place would have no value
 *    for its neighbours.
 */
struct vsir_sink_state
{
    /* The structured blocks of the program: the program or a hull shader
     * phase, the arms of selections, the bodies of loops and switches. */
    struct vsir_sink_block
    {
        unsigned int parent;
        unsigned int depth;
        /* The instruction that begins the selection, loop or switch, and the one that ends the block. */
        unsigned int start, end;
        unsigned int first;
        unsigned int last_exit;
        bool is_arm;
        bool leaves;
    } *blocks;
    size_t block_count, block_capacity;

    /* Places in a block that are reached only by some of the paths which reach
     * the block's beginning. */
    struct vsir_sink_exit
    {
        unsigned int idx;
        unsigned int prev;
    } *exits;
    size_t exit_count, exit_capacity;

    /* The block each instruction is in, the instruction before which it is
     * emitted, and the next one emitted there. */
    struct vsir_sink_instruction
    {
        unsigned int block;
        unsigned int place;
        unsigned int first_moved, next_moved;
    } *instructions;

    struct vsir_sink_ssa
    {
        unsigned int definition;
        unsigned int first_use;
        /* Not written exactly once ahead of all uses. */
        bool irregular;
        bool fixed;
    } *ssas;

    struct vsir_sink_use
    {
        unsigned int ins;
        unsigned int next;
    } *uses;
    size_t use_count, use_capacity;

    /* The first instruction after the current one that writes each temp. */
    unsigned int *next_temp_write;
};

static unsigned int vsir_sink_begin_block(struct vsir_sink_state *state,
        unsigned int parent, unsigned int start, unsigned int first, bool is_arm)
{
    struct vsir_sink_block *block;

    if (!vkd3d_array_reserve((void **)&state->blocks, &state->block_capacity,
            state->block_count + 1, sizeof(*state->blocks)))
        return ~0u;

    block = &state->blocks[state->block_count];
    block->parent = parent;
    block->depth = parent == ~0u ? 0 : state->blocks[parent].depth + 1;
    block->start = start;
    block->end = ~0u;
    block->first = first;
    block->last_exit = ~0u;
    block->is_arm = is_arm;
    block->leaves = false;

    return state->block_count++;
}

static bool vsir_sink_add_exit(struct vsir_sink_state *state, unsigned int block, unsigned int idx)
{
    if (!vkd3d_array_reserve((void **)&state->exits, &state->exit_capacity,
            state->exit_count + 1, sizeof(*state->exits)))
        return false;

    state->exits[state->exit_count].idx = idx;
    state->exits[state->exit_count].prev = state->blocks[block].last_exit;
    state->blocks[block].last_exit = state->exit_count++;

    return true;
}

static bool vsir_sink_add_uses(struct vsir_sink_state *state, const struct vsir_operand *reg,
        unsigned int ins_idx, bool fixed)
{
    struct vsir_sink_ssa *ssa;

    for (unsigned int i = 0; i < reg->idx_count; ++i)
    {
        if (reg->idx[i].rel_addr && !vsir_sink_add_uses(state, &reg->idx[i].rel_addr->reg, ins_idx, fixed))
            return false;
    }

    if (reg->type != VSIR_REGISTER_SSA)
        return true;

    if (!vkd3d_array_reserve((void **)&state->uses, &state->use_capacity,
            state->use_count + 1, sizeof(*state->uses)))
        return false;

    ssa = &state->ssas[reg->idx[0].offset];
    /* Not written yet: the value comes from an earlier iteration of a loop. */
    if (ssa->definition == ~0u)
        ssa->irregular = true;
    if (fixed)
        ssa->fixed = true;
    state->uses[state->use_count].ins = ins_idx;
    state->uses[state->use_count].next = ssa->first_use;
    ssa->first_use = state->use_count++;

    return true;
}

static enum vkd3d_result vsir_sink_scan(struct vsir_sink_state *state, struct vsir_program *program)
{
    unsigned int current, parent, block, idx = 0;
    struct vkd3d_shader_instruction *ins;
    struct vsir_program_iterator it;

    if ((current = vsir_sink_begin_block(state, ~0u, 0, 0, false)) == ~0u)
        return VKD3D_ERROR_OUT_OF_MEMORY;

    it = vsir_program_iterator(&program->instructions);
    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it), ++idx)
    {
        bool fixed = vsir_opcode_takes_derivatives(ins->opcode);

        parent = state->blocks[current].parent;

        switch (ins->opcode)
        {
            case VSIR_OP_HS_CONTROL_POINT_PHASE:
            case VSIR_OP_HS_FORK_PHASE:
            case VSIR_OP_HS_JOIN_PHASE:
                if ((current = vsir_sink_begin_block(state, ~0u, idx, idx + 1, false)) == ~0u)
                    return VKD3D_ERROR_OUT_OF_MEMORY;
                break;

            case VSIR_OP_ELSE:
                block = vsir_sink_begin_block(state, parent, state->blocks[current].start, idx + 1, true);
                if (block == ~0u)
                    return VKD3D_ERROR_OUT_OF_MEMORY;
                state->blocks[block].leaves = state->blocks[current].leaves;
                state->blocks[current].end = idx;
                current = block;
                break;

            case VSIR_OP_ENDIF:
                if (state->blocks[current].leaves && !vsir_sink_add_exit(state, parent, idx + 1))
                    return VKD3D_ERROR_OUT_OF_MEMORY;
                state->blocks[current].end = idx;
                current = parent;
                break;

            case VSIR_OP_ENDLOOP:
            case VSIR_OP_ENDREP:
            case VSIR_OP_ENDSWITCH:
                state->blocks[current].end = idx;
                current = parent;
                break;

            case VSIR_OP_BREAK:
            case VSIR_OP_CONTINUE:
            case VSIR_OP_RET:
                for (block = current; block != ~0u && state->blocks[block].is_arm; block = state->blocks[block].parent)
                    state->blocks[block].leaves = true;
                break;

            case VSIR_OP_BREAKC:
            case VSIR_OP_BREAKP:
            case VSIR_OP_CONTINUEP:
            case VSIR_OP_RETP:
                if (!vsir_sink_add_exit(state, current, idx + 1))
                    return VKD3D_ERROR_OUT_OF_MEMORY;
                break;

            default:
                break;
        }

        state->instructions[idx].block = current;
        state->instructions[idx].place = idx;
        state->instructions[idx].first_moved = ~0u;
        state->instructions[idx].next_moved = ~0u;

        for (unsigned int i = 0; i < ins->src_count; ++i)
        {
            if (!vsir_sink_add_uses(state, &ins->src[i].reg, idx, fixed))
                return VKD3D_ERROR_OUT_OF_MEMORY;
        }

        for (unsigned int i = 0; i < ins->dst_count; ++i)
        {
            const struct vsir_operand *reg = &ins->dst[i].reg;

            for (unsigned int j = 0; j < reg->idx_count; ++j)
            {
                if (reg->idx[j].rel_addr
                        && !vsir_sink_add_uses(state, &reg->idx[j].rel_addr->reg, idx, fixed))
                    return VKD3D_ERROR_OUT_OF_MEMORY;
            }
            if (reg->type == VSIR_REGISTER_SSA)
            {
                struct vsir_sink_ssa *ssa = &state->ssas[reg->idx[0].offset];

                if (ssa->definition != ~0u)
                    ssa->irregular = true;
                ssa->definition = idx;
            }
        }

        switch (ins->opcode)
        {
            case VSIR_OP_IF:
            case VSIR_OP_IFC:
                if ((current = vsir_sink_begin_block(state, current, idx, idx + 1, true)) == ~0u)
                    return VKD3D_ERROR_OUT_OF_MEMORY;
                break;

            case VSIR_OP_LOOP:
            case VSIR_OP_REP:
            case VSIR_OP_SWITCH:
                if ((current = vsir_sink_begin_block(state, current, idx, idx + 1, false)) == ~0u)
                    return VKD3D_ERROR_OUT_OF_MEMORY;
                break;

            default:
                break;
        }
    }

    return VKD3D_OK;
}

/* Whether a source has the value it has now at every place before "*limit",
 * which is lowered to the first one where it doesn't. */
static bool vsir_sink_limit_by_source(const struct vsir_sink_state *state,
        const struct vsir_program *program, const struct vsir_operand *reg, unsigned int *limit)
{
    for (unsigned int i = 0; i < reg->idx_count; ++i)
    {
        if (reg->idx[i].rel_addr
                && !vsir_sink_limit_by_source(state, program, &reg->idx[i].rel_addr->reg, limit))
            return false;
    }

    if (reg->type == VSIR_REGISTER_TEMP)
    {
        *limit = min(*limit, state->next_temp_write[reg->idx[0].offset]);
        return true;
    }

    return reg->type == VSIR_REGISTER_NULL || is_read_only(program, reg->type);
}

static bool vsir_sink_can_move(const struct vsir_sink_state *state, const struct vsir_program *program,
        const struct vkd3d_shader_instruction *ins, unsigned int *limit)
{
    bool writes_ssa = false;

    if (vsir_instruction_has_side_effects(ins) || vsir_instruction_is_dcl(ins)
            || vsir_opcode_takes_derivatives(ins->opcode) || ins->opcode == VSIR_OP_NOP
            || ins->opcode == VSIR_OP_PHI || ins->predicate || ins->coissue)
        return false;

    for (unsigned int i = 0; i < ins->dst_count; ++i)
    {
        if (ins->dst[i].reg.type == VSIR_REGISTER_NULL)
            continue;
        if (ins->dst[i].reg.type != VSIR_REGISTER_SSA || state->ssas[ins->dst[i].reg.idx[0].offset].fixed
                || state->ssas[ins->dst[i].reg.idx[0].offset].irregular)
            return false;
        writes_ssa = true;
    }
    if (!writes_ssa)
        return false;

    for (unsigned int i = 0; i < ins->src_count; ++i)
    {
        if (!vsir_sink_limit_by_source(state, program, &ins->src[i].reg, limit))
            return false;
    }

    return true;
}

static unsigned int vsir_sink_common_block(const struct vsir_sink_state *state, unsigned int a, unsigned int b)
{
    const struct vsir_sink_block *blocks = state->blocks;

    while (a != b)
    {
        if (a == ~0u || b == ~0u)
            return ~0u;
        if (blocks[a].depth >= blocks[b].depth)
            a = blocks[a].parent;
        else
            b = blocks[b].parent;
    }

    return a;
}

/* The place of instruction "idx" in an enclosing block: its own, or the beginning of the selection, loop or
 * switch of that block which it is in. */
static unsigned int vsir_sink_place_in_block(const struct vsir_sink_state *state, unsigned int idx, unsigned int block)
{
    unsigned int place = state->instructions[idx].place, b;

    for (b = state->instructions[idx].block; b != block; b = state->blocks[b].parent)
        place = state->blocks[b].start;

    return place;
}

static void vsir_sink_instruction(struct vsir_sink_state *state, const struct vsir_program *program,
        const struct vkd3d_shader_instruction *ins, unsigned int idx)
{
    unsigned int block = ~0u, first_use = ~0u, limit = ~0u, place, b, u, i;
    struct vsir_sink_instruction *info = &state->instructions[idx];
    const unsigned int origin = info->block;

    if (!vsir_sink_can_move(state, program, ins, &limit))
        return;

    for (i = 0; i < ins->dst_count; ++i)
    {
        if (ins->dst[i].reg.type != VSIR_REGISTER_SSA)
            continue;
        for (u = state->ssas[ins->dst[i].reg.idx[0].offset].first_use; u != ~0u; u = state->uses[u].next)
        {
            b = state->instructions[state->uses[u].ins].block;
            if (block == ~0u)
                block = b;
            else if ((block = vsir_sink_common_block(state, block, b)) == ~0u)
                return;
        }
    }
    if (block == ~0u || vsir_sink_common_block(state, block, origin) != origin)
        return;

    for (b = block; b != origin; b = state->blocks[b].parent)
    {
        if (!state->blocks[b].is_arm)
            block = state->blocks[b].parent;
    }

    for (i = 0; i < ins->dst_count; ++i)
    {
        if (ins->dst[i].reg.type != VSIR_REGISTER_SSA)
            continue;
        for (u = state->ssas[ins->dst[i].reg.idx[0].offset].first_use; u != ~0u; u = state->uses[u].next)
            first_use = min(first_use, vsir_sink_place_in_block(state, state->uses[u].ins, block));
    }

    /* The last place in the block that fewer paths reach than its beginning, and that is before the first use. */
    place = block == origin ? idx : state->blocks[block].first;
    for (i = state->blocks[block].last_exit; i != ~0u; i = state->exits[i].prev)
    {
        if (state->exits[i].idx <= first_use)
        {
            place = max(place, state->exits[i].idx);
            break;
        }
    }

    /* A source that changes on the way keeps the instruction where it is. */
    if (place <= idx || place > limit)
        return;

    info->block = block;
    info->place = place;
    info->next_moved = state->instructions[place].first_moved;
    state->instructions[place].first_moved = idx;
}

static void vsir_sink_state_cleanup(struct vsir_sink_state *state)
{
    vkd3d_free(state->next_temp_write);
    vkd3d_free(state->uses);
    vkd3d_free(state->ssas);
    vkd3d_free(state->instructions);
    vkd3d_free(state->exits);
    vkd3d_free(state->blocks);
}

static enum vkd3d_result vsir_sink_state_init(struct vsir_sink_state *state, struct vsir_program *program)
{
    enum vkd3d_result ret = VKD3D_ERROR_OUT_OF_MEMORY;

    memset(state, 0, sizeof(*state));
    if (!(state->instructions = vkd3d_calloc(program->instructions.count, sizeof(*state->instructions)))
            || !(state->ssas = vkd3d_calloc(program->ssa_count, sizeof(*state->ssas)))
            || !(state->next_temp_write = vkd3d_calloc(program->temp_count + 1, sizeof(*state->next_temp_write))))
        goto fail;
    for (unsigned int i = 0; i < program->ssa_count; ++i)
    {
        state->ssas[i].definition = ~0u;
        state->ssas[i].first_use = ~0u;
    }
    memset(state->next_temp_write, 0xff, (program->temp_count + 1) * sizeof(*state->next_temp_write));

    if ((ret = vsir_sink_scan(state, program)) < 0)
        goto fail;

    return VKD3D_OK;

fail:
    vsir_sink_state_cleanup(state);
    return ret;
}

static enum vkd3d_result vsir_program_sink(struct vsir_program *program, struct vsir_transformation_context *ctx)
{
    struct vkd3d_shader_instruction_array *array = &program->instructions, sunk = {0};
    struct vkd3d_shader_instruction *ins;
    struct vsir_sink_state state;
    unsigned int moved_count = 0;
    enum vkd3d_result ret;

    if (!program->ssa_count || !array->count)
        return VKD3D_OK;

    if ((ret = vsir_sink_state_init(&state, program)) < 0)
        return ret;

    /* From the last instruction back: the users of a value have their places before it gets its own. */
    for (unsigned int i = array->count; i--;)
    {
        ins = &array->elements[i];
        vsir_sink_instruction(&state, program, ins, i);
        if (state.instructions[i].place != i)
            ++moved_count;
        for (unsigned int j = 0; j < ins->dst_count; ++j)
        {
            if (ins->dst[j].reg.type == VSIR_REGISTER_TEMP)
                state.next_temp_write[ins->dst[j].reg.idx[0].offset] = i;
        }
    }
    if (!moved_count)
        goto done;

    ret = VKD3D_ERROR_OUT_OF_MEMORY;
    if (!shader_instruction_array_init(&sunk, array->count))
        goto done;
    for (unsigned int i = 0; i < array->count; ++i)
    {
        for (unsigned int j = state.instructions[i].first_moved; j != ~0u; j = state.instructions[j].next_moved)
        {
            if (!(ins = shader_instruction_array_append(&sunk)))
            {
                shader_instruction_array_cleanup(&sunk);
                goto done;
            }
            *ins = array->elements[j];
        }
        if (state.instructions[i].place != i)
            continue;
        if (!(ins = shader_instruction_array_append(&sunk)))
        {
            shader_instruction_array_cleanup(&sunk);
            goto done;
        }
        *ins = array->elements[i];
    }
    vsir_program_replace_instructions(program, &sunk);
    TRACE("Moved %u instructions to where their results are used.\n", moved_count);
    ret = VKD3D_OK;

done:
    vsir_sink_state_cleanup(&state);
    return ret;
}

static bool vsir_src_operand_replace_ssa_by_temp(struct vsir_src_operand *src,
        unsigned int ssa_idx, unsigned int temp_idx)
{
    bool replaced = false;

    for (unsigned int i = 0; i < src->reg.idx_count; ++i)
    {
        if (src->reg.idx[i].rel_addr)
            replaced |= vsir_src_operand_replace_ssa_by_temp(src->reg.idx[i].rel_addr, ssa_idx, temp_idx);
    }

    if (src->reg.type != VSIR_REGISTER_SSA || src->reg.idx[0].offset != ssa_idx)
        return replaced;

    src->reg.type = VSIR_REGISTER_TEMP;
    src->reg.idx[0].offset = temp_idx;
    return true;
}

/*
 * WINESKIN: This pass replaces srN by rM in the instructions that follow
 *
 *      mov srN, rM
 *
 * as long as rM has the value it had there. PHIs are such MOVs; those at the beginning of a loop copy temporaries that
 * are written at its end, after most uses.
 *
 * Only uses in the block of the MOV or in one inside it are considered: between the MOV and such a use, only the
 * instructions between them in program order are executed, and where the use is in a loop inside the block,
 * those up to the end of that loop.
 *
 * A value that a loop leaves alone becomes "mov rM, rM" at its end, which is removed.
 */
static enum vkd3d_result vsir_program_propagate_temps(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    struct vkd3d_shader_instruction_array *array = &program->instructions;
    struct vkd3d_shader_instruction *ins, *user;
    unsigned int block, end, next_write, use, u;
    struct vsir_sink_state state;
    enum vkd3d_result ret;

    if (!program->ssa_count || !program->temp_count || !array->count)
        return VKD3D_OK;
    if ((ret = vsir_sink_state_init(&state, program)) < 0)
        return ret;

    for (unsigned int i = array->count; i--;)
    {
        const struct vsir_dst_operand *dst;
        const struct vsir_src_operand *src;
        const struct vsir_sink_ssa *ssa;

        ins = &array->elements[i];
        dst = ins->dst;
        src = ins->src;

        if (ins->opcode == VSIR_OP_MOV && !ins->predicate && dst->reg.type == VSIR_REGISTER_SSA
                && dst->reg.dimension == VSIR_DIMENSION_SCALAR && !dst->modifiers && !dst->shift
                && src->reg.type == VSIR_REGISTER_TEMP && src->reg.dimension == VSIR_DIMENSION_SCALAR && !src->modifiers
                && !data_type_is_64_bit(dst->reg.data_type) && !data_type_is_64_bit(src->reg.data_type)
                && !(ssa = &state.ssas[dst->reg.idx[0].offset])->irregular)
        {
            next_write = state.next_temp_write[src->reg.idx[0].offset];
            for (u = ssa->first_use; u != ~0u; u = state.uses[u].next)
            {
                use = state.uses[u].ins;
                end = ~0u;
                for (block = state.instructions[use].block; block != ~0u && block != state.instructions[i].block;
                        block = state.blocks[block].parent)
                {
                    if (!state.blocks[block].is_arm)
                        end = state.blocks[block].end;
                }
                /* An instruction that writes the temp may read it. */
                if (block == ~0u || (end == ~0u ? next_write < use : next_write <= end))
                    continue;

                user = &array->elements[use];
                for (unsigned int j = 0; j < user->src_count; ++j)
                {
                    if (!vsir_operand_clone_indirect_indices(&user->src[j].reg, program))
                        goto fail;
                    vsir_src_operand_replace_ssa_by_temp(&user->src[j], dst->reg.idx[0].offset, src->reg.idx[0].offset);
                }
                for (unsigned int j = 0; j < user->dst_count; ++j)
                {
                    struct vsir_operand *reg = &user->dst[j].reg;

                    if (!vsir_operand_clone_indirect_indices(reg, program))
                        goto fail;
                    for (unsigned int k = 0; k < reg->idx_count; ++k)
                    {
                        if (reg->idx[k].rel_addr)
                            vsir_src_operand_replace_ssa_by_temp(reg->idx[k].rel_addr,
                                    dst->reg.idx[0].offset, src->reg.idx[0].offset);
                    }
                }

                if (user->opcode == VSIR_OP_MOV && !user->predicate && user->src[0].reg.type == VSIR_REGISTER_TEMP
                        && user->dst[0].reg.type == VSIR_REGISTER_TEMP && !user->src[0].modifiers
                        && !user->dst[0].modifiers && !user->dst[0].shift
                        && user->src[0].reg.dimension == VSIR_DIMENSION_SCALAR
                        && user->dst[0].reg.dimension == VSIR_DIMENSION_SCALAR
                        && user->src[0].reg.idx[0].offset == user->dst[0].reg.idx[0].offset)
                    vkd3d_shader_instruction_make_nop(user);
            }
        }

        for (unsigned int j = 0; j < ins->dst_count; ++j)
        {
            if (ins->dst[j].reg.type == VSIR_REGISTER_TEMP)
                state.next_temp_write[ins->dst[j].reg.idx[0].offset] = i;
        }
    }

    vsir_sink_state_cleanup(&state);
    return VKD3D_OK;

fail:
    vsir_sink_state_cleanup(&state);
    return VKD3D_ERROR_OUT_OF_MEMORY;
}

static void vsir_optimize(struct vsir_transformation_context *ctx)
{
    do
    {
        ctx->progress = false;
        vsir_transform(ctx, vsir_program_copy_propagation);
        vsir_transform(ctx, vsir_program_output_copy_hoisting);
        vsir_transform(ctx, vsir_program_cse);
        vsir_transform(ctx, vsir_program_dce);
    }
    while (ctx->progress);
}

enum vkd3d_result vsir_program_optimize(struct vsir_program *program, uint64_t config_flags,
        const struct vkd3d_shader_compile_info *compile_info, struct vkd3d_shader_message_context *message_context)
{
    struct vsir_transformation_context ctx;

    vsir_transformation_context_init(&ctx, program, config_flags, compile_info, message_context);
    vsir_optimize(&ctx);
    /* WINESKIN: other sources come from compilers that made their code for the target. */
    if (vkd3d_shader_source_type_is_sm6(compile_info->source_type))
    {
        vsir_transform(&ctx, vsir_program_join_vectors);
        if (ctx.progress)
            vsir_optimize(&ctx);
        vsir_transform(&ctx, vsir_program_sink);
        vsir_transform(&ctx, vsir_program_propagate_temps);
        vsir_transform(&ctx, vsir_program_dce);
    }

    if (TRACE_ON() && ctx.result >= 0)
        vsir_program_trace(program);

    return ctx.result;
}

static enum vkd3d_result vsir_allocate_temp_registers_transform(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    enum vkd3d_result ret;

    /* WINESKIN: DXIL programs, whose values carry their kind (the program says shader model 5 by now). */
    if ((ret = vsir_allocate_temp_registers(program, ctx->message_context,
            vkd3d_shader_source_type_is_sm6(ctx->compile_info->source_type))) < 0)
        return ret;
    if (ctx->compile_info->target_type == VKD3D_SHADER_TARGET_DXBC_TPF)
        ret = vsir_update_dcl_temps(program, ctx->message_context);

    return ret;
}

/* Wrapper for vsir_allocate_temp_registers() that also performs validation. */
enum vkd3d_result vsir_program_allocate_temp_registers(struct vsir_program *program, uint64_t config_flags,
        const struct vkd3d_shader_compile_info *compile_info, struct vkd3d_shader_message_context *message_context)
{
    struct vsir_transformation_context ctx;

    vsir_transformation_context_init(&ctx, program, config_flags, compile_info, message_context);
    vsir_transform(&ctx, vsir_allocate_temp_registers_transform);

    if (TRACE_ON() && ctx.result >= 0)
        vsir_program_trace(program);

    return ctx.result;
}

/* Transformations which should happen at parse time, i.e. before scan
 * information is returned to the user.
 *
 * In particular, some passes need to modify the signature, and
 * vkd3d_shader_scan() should report the modified signature for the given
 * target. */
enum vkd3d_result vsir_program_transform_early(struct vsir_program *program, uint64_t config_flags,
        const struct vkd3d_shader_compile_info *compile_info, struct vkd3d_shader_message_context *message_context)
{
    struct vsir_transformation_context ctx;

    vsir_transformation_context_init(&ctx, program, config_flags, compile_info, message_context);

    /* For vsir_program_ensure_diffuse(). */
    if (program->shader_version.major <= 2)
        vsir_transform(&ctx, vsir_program_add_diffuse_output);

    /* For vsir_program_insert_fragment_fog(). */
    vsir_transform(&ctx, vsir_program_add_fog_input);

    /* For vsir_program_insert_vertex_fog(). */
    vsir_transform(&ctx, vsir_program_add_fog_output);

    return ctx.result;
}

enum vkd3d_result vsir_program_lower_d3dbc(struct vsir_program *program, uint64_t config_flags,
        const struct vkd3d_shader_compile_info *compile_info, struct vkd3d_shader_message_context *message_context)
{
    struct vsir_transformation_context ctx;

    vsir_transformation_context_init(&ctx, program, config_flags, compile_info, message_context);
    vsir_transform(&ctx, vsir_program_lower_d3dbc_loops);
    vsir_transform(&ctx, vsir_program_lower_d3dbc_instructions);

    if (program->shader_version.major == 1 && program->shader_version.type == VKD3D_SHADER_TYPE_PIXEL)
    {
        if (program->shader_version.minor < 4)
            vsir_transform(&ctx, vsir_program_lower_texture_writes);

        vsir_transform(&ctx, vsir_program_normalise_ps1_output);
    }

    if (program->shader_version.major == 3 && program->shader_version.type == VKD3D_SHADER_TYPE_VERTEX)
        vsir_transform(&ctx, vsir_program_normalise_vs3_point_size_output);
    if (program->shader_version.major <= 2 && program->shader_version.type == VKD3D_SHADER_TYPE_VERTEX)
        vsir_transform(&ctx, vsir_program_clamp_vs2_color_output);

    if (TRACE_ON() && ctx.result >= 0)
        vsir_program_trace(program);

    return ctx.result;
}

enum vkd3d_result vsir_program_transform(struct vsir_program *program, uint64_t config_flags,
        const struct vkd3d_shader_compile_info *compile_info, struct vkd3d_shader_message_context *message_context)
{
    struct vsir_transformation_context ctx;

    vsir_transformation_context_init(&ctx, program, config_flags, compile_info, message_context);
    vsir_transform(&ctx, vsir_program_lower_modifiers);
    vsir_transform(&ctx, vsir_program_lower_instructions);

    if (program->shader_version.major >= 6)
    {
        vsir_transform(&ctx, vsir_program_materialise_phi_ssas_to_temps);
        vsir_transform(&ctx, vsir_program_lower_switch_to_selection_ladder);
        vsir_transform(&ctx, vsir_program_structurize);

        vsir_optimize(&ctx);

        if (compile_info->target_type != VKD3D_SHADER_TARGET_MSL)
        {
            vsir_transform(&ctx, vsir_program_flatten_control_flow_constructs);
            vsir_transform(&ctx, vsir_program_materialize_undominated_ssas_to_temps);
        }
    }
    else
    {
        vsir_transform(&ctx, vsir_program_ensure_ret);

        if (program->shader_version.major <= 2)
            vsir_transform(&ctx, vsir_program_ensure_diffuse);

        if (program->shader_version.major < 4)
            vsir_transform(&ctx, vsir_program_normalize_addr);

        if (program->shader_version.type != VKD3D_SHADER_TYPE_PIXEL)
            vsir_transform(&ctx, vsir_program_remap_output_signature);

        if (program->shader_version.type == VKD3D_SHADER_TYPE_HULL)
            vsir_transform(&ctx, vsir_program_flatten_hull_shader_phases);

        vsir_transform(&ctx, instruction_array_normalise_hull_shader_control_point_io);
        vsir_transform(&ctx, vsir_program_normalise_io_registers);
        vsir_transform(&ctx, vsir_program_normalise_flat_constants);

        vsir_optimize(&ctx);

        vsir_transform(&ctx, vsir_program_remove_dead_code);

        if (compile_info->target_type != VKD3D_SHADER_TARGET_GLSL
                && compile_info->target_type != VKD3D_SHADER_TARGET_MSL)
            vsir_transform(&ctx, vsir_program_flatten_control_flow_constructs);
    }

    vsir_transform(&ctx, vsir_program_apply_flat_interpolation);
    vsir_transform(&ctx, vsir_program_insert_alpha_test);
    vsir_transform(&ctx, vsir_program_insert_clip_planes);
    vsir_transform(&ctx, vsir_program_normalise_clip_cull);
    vsir_transform(&ctx, vsir_program_insert_point_size);
    vsir_transform(&ctx, vsir_program_insert_point_size_clamp);
    vsir_transform(&ctx, vsir_program_insert_point_coord);
    vsir_transform(&ctx, vsir_program_insert_fragment_fog);
    vsir_transform(&ctx, vsir_program_insert_vertex_fog);

    if (TRACE_ON() && ctx.result >= 0)
        vsir_program_trace(program);

    return ctx.result;
}

/* WINESKIN: the register space of the ranges that vsir_program_resolve_descriptor_indices() declares;
 * Direct3D 12 reserves spaces from 0xfffffff0 on, so that no shader has it. */
#define SM5_INDEX_SLOT_SPACE (~0u)
/* The registers of an index slot's window: the keys of four vectors. */
#define SM5_INDEX_WINDOW_MAX 16

/* WINESKIN: a shader model 5.1 (or 4.x/5.0) program written back as 4.x/5.0 bytecode for a Direct3D 11
 * device: each descriptor range of the program moves to the flat register its binding in the interface
 * info gives (binding.binding is the register of the binding's first descriptor), in space 0; a range of
 * several descriptors becomes one declaration per register, as 5.0 has no ranges; and the operands that
 * name a range follow it. Without interface info the registers stay as they are. */
struct sm5_descriptor_remap
{
    enum vsir_register_type type;
    unsigned int range_id, first, base, count;
    /* Of an index slot with a window, the first word of the keys in the constant buffer; ~0u otherwise. */
    unsigned int key;
};

static enum vkd3d_shader_descriptor_type sm5_remap_descriptor_type(enum vsir_register_type type)
{
    switch (type)
    {
        case VSIR_REGISTER_CONSTBUFFER: return VKD3D_SHADER_DESCRIPTOR_TYPE_CBV;
        case VSIR_REGISTER_RESOURCE: return VKD3D_SHADER_DESCRIPTOR_TYPE_SRV;
        case VSIR_REGISTER_UAV: return VKD3D_SHADER_DESCRIPTOR_TYPE_UAV;
        case VSIR_REGISTER_SAMPLER: return VKD3D_SHADER_DESCRIPTOR_TYPE_SAMPLER;
        default: return VKD3D_SHADER_DESCRIPTOR_TYPE_FORCE_32BIT;
    }
}

static enum vkd3d_shader_visibility sm5_remap_visibility(enum vkd3d_shader_type type)
{
    switch (type)
    {
        case VKD3D_SHADER_TYPE_VERTEX: return VKD3D_SHADER_VISIBILITY_VERTEX;
        case VKD3D_SHADER_TYPE_HULL: return VKD3D_SHADER_VISIBILITY_HULL;
        case VKD3D_SHADER_TYPE_DOMAIN: return VKD3D_SHADER_VISIBILITY_DOMAIN;
        case VKD3D_SHADER_TYPE_GEOMETRY: return VKD3D_SHADER_VISIBILITY_GEOMETRY;
        case VKD3D_SHADER_TYPE_PIXEL: return VKD3D_SHADER_VISIBILITY_PIXEL;
        case VKD3D_SHADER_TYPE_COMPUTE: return VKD3D_SHADER_VISIBILITY_COMPUTE;
        default: return VKD3D_SHADER_VISIBILITY_ALL;
    }
}

/* The declaration's register (with its range ID) and range, or NULL for other instructions. */
static struct vsir_register_range *sm5_remap_declaration(struct vkd3d_shader_instruction *ins,
        struct vsir_operand **reg)
{
    switch (ins->opcode)
    {
        case VSIR_OP_DCL_CONSTANT_BUFFER:
            *reg = &ins->declaration.cb.src.reg;
            return &ins->declaration.cb.range;
        case VSIR_OP_DCL_SAMPLER:
            *reg = &ins->declaration.sampler.src.reg;
            return &ins->declaration.sampler.range;
        case VSIR_OP_DCL:
        case VSIR_OP_DCL_UAV_TYPED:
            *reg = &ins->declaration.semantic.resource.reg.reg;
            return &ins->declaration.semantic.resource.range;
        case VSIR_OP_DCL_RESOURCE_RAW:
        case VSIR_OP_DCL_UAV_RAW:
            *reg = &ins->declaration.raw_resource.resource.reg.reg;
            return &ins->declaration.raw_resource.resource.range;
        case VSIR_OP_DCL_RESOURCE_STRUCTURED:
        case VSIR_OP_DCL_UAV_STRUCTURED:
            *reg = &ins->declaration.structured_resource.resource.reg.reg;
            return &ins->declaration.structured_resource.resource.range;
        default:
            return NULL;
    }
}

static void sm5_remap_operand(struct vsir_operand *reg, const struct sm5_descriptor_remap *remaps, size_t count)
{
    size_t i, j;

    for (j = 0; j < reg->idx_count; ++j)
    {
        if (reg->idx[j].rel_addr)
            sm5_remap_operand(&reg->idx[j].rel_addr->reg, remaps, count);
    }
    if (sm5_remap_descriptor_type(reg->type) == VKD3D_SHADER_DESCRIPTOR_TYPE_FORCE_32BIT || reg->idx_count < 2)
        return;
    for (i = 0; i < count; ++i)
    {
        if (remaps[i].type == reg->type && remaps[i].range_id == reg->idx[0].offset)
        {
            reg->idx[1].offset = remaps[i].base + (reg->idx[1].offset - remaps[i].first);
            return;
        }
    }
}

static bool sm5_is_indexed_descriptor(const struct vsir_operand *reg)
{
    return sm5_remap_descriptor_type(reg->type) != VKD3D_SHADER_DESCRIPTOR_TYPE_FORCE_32BIT
            && reg->idx_count >= 2 && reg->idx[1].rel_addr;
}

/* The first operand of an instruction that names a descriptor through a register index, and the number of them. */
static struct vsir_operand *sm5_indexed_descriptor(struct vkd3d_shader_instruction *ins, unsigned int *count)
{
    struct vsir_operand *reg, *first = NULL;
    size_t i;

    *count = 0;
    for (i = 0; i < ins->dst_count + ins->src_count; ++i)
    {
        reg = i < ins->dst_count ? &ins->dst[i].reg : &ins->src[i - ins->dst_count].reg;
        if (!sm5_is_indexed_descriptor(reg))
            continue;
        if (!first)
            first = reg;
        ++*count;
    }
    return first;
}

static const struct sm5_descriptor_remap *sm5_find_remap(const struct vsir_operand *reg,
        const struct sm5_descriptor_remap *remaps, size_t count)
{
    size_t i;

    for (i = 0; i < count; ++i)
    {
        if (remaps[i].type == reg->type && remaps[i].range_id == reg->idx[0].offset)
            return &remaps[i];
    }
    return NULL;
}

/* Temps for the index and the tests of an instruction's operand. The copies of an instruction that indexes several
 * descriptors are lowered inside the tests of the first one, whose temps they leave alone: they have fewer such
 * operands left, and the temps go by that number. No instruction has more than SM5_INDEXING_DEPTH. */
#define SM5_INDEXING_DEPTH 8
struct sm5_indexing_temps
{
    unsigned int index[SM5_INDEXING_DEPTH], condition[SM5_INDEXING_DEPTH][SM5_INDEX_WINDOW_MAX / 4];
};

static unsigned int sm5_get_indexing_temp(struct vsir_program *program, unsigned int *temp)
{
    if (*temp == ~0u)
        *temp = program->temp_count++;
    return *temp;
}

static void sm5_init_temp_src(struct vsir_src_operand *src, unsigned int temp, enum vsir_data_type data_type,
        uint32_t swizzle)
{
    vsir_src_operand_init(src, VSIR_REGISTER_TEMP, data_type, 1);
    src->reg.idx[0].offset = temp;
    src->reg.dimension = VSIR_DIMENSION_VEC4;
    src->swizzle = swizzle;
}

static void sm5_init_temp_dst(struct vsir_dst_operand *dst, unsigned int temp, enum vsir_data_type data_type,
        uint32_t write_mask)
{
    vsir_dst_operand_init_temp_u32(dst, temp);
    dst->reg.data_type = data_type;
    dst->reg.dimension = VSIR_DIMENSION_VEC4;
    dst->write_mask = write_mask;
}

static bool sm5_init_if(struct vsir_program *program, struct vkd3d_shader_instruction *ins,
        const struct vkd3d_shader_location *location, unsigned int temp, unsigned int component)
{
    if (!vsir_instruction_init_with_params(program, ins, location, VSIR_OP_IF, 0, 1))
        return false;
    ins->flags = VKD3D_SHADER_CONDITIONAL_OP_NZ;
    sm5_init_temp_src(&ins->src[0], temp, VSIR_DATA_U32,
            vkd3d_shader_create_swizzle(component, component, component, component));
    return true;
}

static bool sm5_init_zero_mov(struct vsir_program *program, struct vkd3d_shader_instruction *ins,
        const struct vkd3d_shader_location *location, const struct vsir_dst_operand *dst)
{
    if (!vsir_instruction_init_with_params(program, ins, location, VSIR_OP_MOV, 1, 1))
        return false;
    ins->dst[0] = *dst;
    ins->dst[0].modifiers = 0;
    ins->dst[0].shift = 0;
    vsir_src_operand_init(&ins->src[0], VSIR_REGISTER_IMMCONST, dst->reg.data_type, 0);
    ins->src[0].reg.dimension = VSIR_DIMENSION_VEC4;
    memset(ins->src[0].reg.u.immconst_u32, 0, sizeof(ins->src[0].reg.u.immconst_u32));
    return true;
}

/* An access to an index slot with a window (struct vkd3d_shader_descriptor_index_slot). The value of the index is
 * compared with the keys, and the instruction runs with the register of the first equal one:
 *     mov t.x, index; ieq c.xyzw, t.xxxx, cb[key / 4].xyzw; ...
 *     if_nz c.x; <instruction on register 0>; else; if_nz c.y; ... else; mov <result>, l(0, 0, 0, 0); endif; ... endif
 * All textures, buffers and samplers of the instruction with these keys have the same index and change together. A
 * constant buffer operand is read into a temp that way, and the instruction follows. */
static enum vkd3d_result sm5_lower_index_window(struct vsir_program *program, struct vsir_program_iterator *it,
        const struct sm5_descriptor_remap *remaps, size_t remap_count, struct vsir_operand *reg, unsigned int depth,
        unsigned int key_id, unsigned int key_register, struct sm5_indexing_temps *temps)
{
    struct vkd3d_shader_instruction *ins = vsir_program_iterator_current(it), original = *ins, access;
    unsigned int index_temp, condition[SM5_INDEX_WINDOW_MAX / 4], value_temp = 0, i, j, n, vectors, results, total;
    const struct sm5_descriptor_remap *remap, *r;
    struct vsir_src_operand index;
    bool cb;

    /* The chain of a constant buffer ends before the instruction, that of a texture has copies of it. */
    for (i = 0; i < ins->src_count; ++i)
    {
        if (ins->src[i].reg.type != VSIR_REGISTER_CONSTBUFFER || !sm5_is_indexed_descriptor(&ins->src[i].reg)
                || !(remap = sm5_find_remap(&ins->src[i].reg, remaps, remap_count)) || remap->key == ~0u)
            continue;
        reg = &ins->src[i].reg;
        break;
    }
    remap = sm5_find_remap(reg, remaps, remap_count);
    n = remap->count;
    vectors = (n + 3) / 4;
    VKD3D_ASSERT(vectors <= ARRAY_SIZE(condition));
    depth = min(depth, SM5_INDEXING_DEPTH) - 1;
    index_temp = sm5_get_indexing_temp(program, &temps->index[depth]);
    for (i = 0; i < vectors; ++i)
        condition[i] = sm5_get_indexing_temp(program, &temps->condition[depth][i]);
    index = *reg->idx[1].rel_addr;

    if ((cb = reg->type == VSIR_REGISTER_CONSTBUFFER))
    {
        value_temp = program->temp_count++;
        if (!vsir_instruction_init_with_params(program, &access, &original.location, VSIR_OP_MOV, 1, 1))
            return VKD3D_ERROR_OUT_OF_MEMORY;
        sm5_init_temp_dst(&access.dst[0], value_temp, reg->data_type, VKD3DSP_WRITEMASK_ALL);
        vsir_src_operand_init(&access.src[0], VSIR_REGISTER_CONSTBUFFER, reg->data_type, 0);
        access.src[0].reg = *reg;
        access.src[0].reg.dimension = VSIR_DIMENSION_VEC4;
        access.src[0].swizzle = VKD3D_SHADER_NO_SWIZZLE;
    }
    else
    {
        access = original;
    }
    for (i = 0, results = 0; i < access.dst_count; ++i)
        results += access.dst[i].reg.type != VSIR_REGISTER_NULL;

    total = 1 + !!reg->idx[1].offset + vectors + 4 * n + results + cb;
    if (!vsir_program_iterator_insert_after(it, total - 1))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    ins = vsir_program_iterator_current(it);

    if (!vsir_instruction_init_with_params(program, ins, &original.location, VSIR_OP_MOV, 1, 1))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    sm5_init_temp_dst(&ins->dst[0], index_temp, VSIR_DATA_U32, VKD3DSP_WRITEMASK_0);
    ins->src[0] = index;
    ins->src[0].reg.data_type = VSIR_DATA_U32;
    if (reg->idx[1].offset)
    {
        ins = vsir_program_iterator_next(it);
        if (!vsir_instruction_init_with_params(program, ins, &original.location, VSIR_OP_IADD, 1, 2))
            return VKD3D_ERROR_OUT_OF_MEMORY;
        sm5_init_temp_dst(&ins->dst[0], index_temp, VSIR_DATA_I32, VKD3DSP_WRITEMASK_0);
        sm5_init_temp_src(&ins->src[0], index_temp, VSIR_DATA_I32, VKD3D_SHADER_SWIZZLE(X, X, X, X));
        vsir_src_operand_init_const_u32(&ins->src[1], reg->idx[1].offset);
        ins->src[1].reg.data_type = VSIR_DATA_I32;
    }
    for (i = 0; i < vectors; ++i)
    {
        ins = vsir_program_iterator_next(it);
        if (!vsir_instruction_init_with_params(program, ins, &original.location, VSIR_OP_IEQ, 1, 2))
            return VKD3D_ERROR_OUT_OF_MEMORY;
        sm5_init_temp_dst(&ins->dst[0], condition[i], VSIR_DATA_U32,
                n - 4 * i >= 4 ? VKD3DSP_WRITEMASK_ALL : (1u << (n - 4 * i)) - 1);
        sm5_init_temp_src(&ins->src[0], index_temp, VSIR_DATA_U32, VKD3D_SHADER_SWIZZLE(X, X, X, X));
        vsir_src_operand_init(&ins->src[1], VSIR_REGISTER_CONSTBUFFER, VSIR_DATA_U32, 3);
        ins->src[1].reg.dimension = VSIR_DIMENSION_VEC4;
        ins->src[1].reg.idx[0].offset = key_id;
        ins->src[1].reg.idx[1].offset = key_register;
        ins->src[1].reg.idx[2].offset = remap->key / 4 + i;
        ins->src[1].swizzle = VKD3D_SHADER_NO_SWIZZLE;
    }

    for (j = 0; j < n; ++j)
    {
        ins = vsir_program_iterator_next(it);
        if (!sm5_init_if(program, ins, &original.location, condition[j / 4], j % 4))
            return VKD3D_ERROR_OUT_OF_MEMORY;

        ins = vsir_program_iterator_next(it);
        if (!vsir_program_iterator_clone_instruction(program, it, &access))
            return VKD3D_ERROR_OUT_OF_MEMORY;
        ins = vsir_program_iterator_current(it);
        for (i = 0; i < ins->src_count; ++i)
        {
            struct vsir_operand *operand = &ins->src[i].reg;

            if (!sm5_is_indexed_descriptor(operand) || (operand->type == VSIR_REGISTER_CONSTBUFFER) != cb
                    || !(r = sm5_find_remap(operand, remaps, remap_count)) || r->key != remap->key)
                continue;
            operand->idx[1].offset = r->base + j;
            operand->idx[1].rel_addr = NULL;
        }

        ins = vsir_program_iterator_next(it);
        vsir_instruction_init(ins, &original.location, VSIR_OP_ELSE);
    }
    for (i = 0; i < access.dst_count; ++i)
    {
        if (access.dst[i].reg.type == VSIR_REGISTER_NULL)
            continue;
        ins = vsir_program_iterator_next(it);
        if (!sm5_init_zero_mov(program, ins, &original.location, &access.dst[i]))
            return VKD3D_ERROR_OUT_OF_MEMORY;
    }
    for (j = 0; j < n; ++j)
    {
        ins = vsir_program_iterator_next(it);
        vsir_instruction_init(ins, &original.location, VSIR_OP_ENDIF);
    }

    if (cb)
    {
        /* "reg" is an operand of the instruction, which moves as a whole. */
        ins = vsir_program_iterator_next(it);
        *ins = original;
        vsir_operand_init(reg, VSIR_REGISTER_TEMP, reg->data_type, 1);
        reg->idx[0].offset = value_temp;
        reg->dimension = VSIR_DIMENSION_VEC4;
    }
    /* What follows comes next and is lowered in turn if it indexes another descriptor. */
    for (j = 1; j < total; ++j)
        vsir_program_iterator_prev(it);
    return VKD3D_OK;
}

/* Shader model 5.0 names descriptors only by constant registers. An instruction that indexes a descriptor
 * array with a register runs once for each element instead, under a test of the index:
 *     mov t.x, index; ieq c.x, t.x, l(0); if_nz c.x; <instruction on element 0>; endif; ieq c.x, t.x, l(1); ...
 * The index is copied first, as the instruction may overwrite the register it came from. The index register
 * counts from the constant part of the operand's register index, which can be below the range's first
 * register: DXIL has the whole index in the register. */
static enum vkd3d_result sm5_lower_descriptor_indexing(struct vsir_program *program,
        const struct sm5_descriptor_remap *remaps, size_t remap_count, unsigned int key_id, unsigned int key_register,
        struct vkd3d_shader_message_context *message_context)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    unsigned int index_temp, condition, j, n, offset, element, depth, remaining;
    struct vkd3d_shader_instruction *ins, original;
    const struct sm5_descriptor_remap *remap;
    struct sm5_indexing_temps temps;
    struct vsir_src_operand index;
    struct vsir_operand *reg;
    enum vkd3d_result ret;

    memset(&temps, 0xff, sizeof(temps));
    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        if (!(reg = sm5_indexed_descriptor(ins, &depth)))
            continue;
        if (!(remap = sm5_find_remap(reg, remaps, remap_count)))
        {
            vkd3d_shader_error(message_context, &ins->location, VKD3D_SHADER_ERROR_TPF_INVALID_REGISTER_RANGE,
                    "Indexed descriptor of type %#x is in range %u, which is not declared.",
                    reg->type, reg->idx[0].offset);
            return VKD3D_ERROR_INVALID_SHADER;
        }
        if (remap->key != ~0u)
        {
            if ((ret = sm5_lower_index_window(program, &it, remaps, remap_count, reg, depth,
                    key_id, key_register, &temps)) < 0)
                return ret;
            continue;
        }
        depth = min(depth, SM5_INDEXING_DEPTH) - 1;
        index_temp = sm5_get_indexing_temp(program, &temps.index[depth]);
        condition = sm5_get_indexing_temp(program, &temps.condition[depth][0]);
        original = *ins;
        index = *reg->idx[1].rel_addr;
        offset = reg->idx[1].offset;
        n = remap->count;

        if (!vsir_program_iterator_insert_after(&it, 4 * n))
            return VKD3D_ERROR_OUT_OF_MEMORY;
        ins = vsir_program_iterator_current(&it);

        if (!vsir_instruction_init_with_params(program, ins, &original.location, VSIR_OP_MOV, 1, 1))
            return VKD3D_ERROR_OUT_OF_MEMORY;
        sm5_init_temp_dst(&ins->dst[0], index_temp, VSIR_DATA_U32, VKD3DSP_WRITEMASK_0);
        ins->src[0] = index;
        ins->src[0].reg.data_type = VSIR_DATA_U32;

        for (j = 0; j < n; ++j)
        {
            element = remap->base + j;

            ins = vsir_program_iterator_next(&it);
            if (!vsir_instruction_init_with_params(program, ins, &original.location, VSIR_OP_IEQ, 1, 2))
                return VKD3D_ERROR_OUT_OF_MEMORY;
            sm5_init_temp_dst(&ins->dst[0], condition, VSIR_DATA_U32, VKD3DSP_WRITEMASK_0);
            sm5_init_temp_src(&ins->src[0], index_temp, VSIR_DATA_U32, VKD3D_SHADER_SWIZZLE(X, X, X, X));
            vsir_src_operand_init_const_u32(&ins->src[1], element - offset);

            ins = vsir_program_iterator_next(&it);
            if (!sm5_init_if(program, ins, &original.location, condition, 0))
                return VKD3D_ERROR_OUT_OF_MEMORY;

            /* The instruction itself, on its own copy of the operands. */
            ins = vsir_program_iterator_next(&it);
            if (!vsir_program_iterator_clone_instruction(program, &it, &original))
                return VKD3D_ERROR_OUT_OF_MEMORY;
            ins = vsir_program_iterator_current(&it);
            reg = sm5_indexed_descriptor(ins, &remaining);
            reg->idx[1].offset = element;
            reg->idx[1].rel_addr = NULL;

            ins = vsir_program_iterator_next(&it);
            vsir_instruction_init(ins, &original.location, VSIR_OP_ENDIF);
        }
        /* The copies come next and are lowered in turn if they index another descriptor. */
        for (j = 0; j < 4 * n; ++j)
            vsir_program_iterator_prev(&it);
    }
    return VKD3D_OK;
}

/* A constant buffer of "size" vectors that the translation adds, at register "cb" of space 0; "*id" gets its range ID. A
 * declaration that is there becomes as large. */
static enum vkd3d_result sm5_declare_constant_buffer(struct vsir_program *program, unsigned int cb, unsigned int size,
        unsigned int *id)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct vkd3d_shader_location location = {0};
    struct vkd3d_shader_instruction *ins;
    struct vsir_register_range *range;
    struct vsir_operand *reg;

    size *= VKD3D_VEC4_SIZE * sizeof(float);
    *id = 0;
    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        if (!(range = sm5_remap_declaration(ins, &reg)))
            continue;
        if (ins->opcode == VSIR_OP_DCL_CONSTANT_BUFFER && range->first == cb && !range->space)
        {
            ins->declaration.cb.size = max(ins->declaration.cb.size, size);
            *id = reg->idx[0].offset;
            return VKD3D_OK;
        }
        *id = max(*id, reg->idx[0].offset + 1);
    }

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        if (ins->opcode != VSIR_OP_NOP && !vsir_instruction_is_dcl(ins))
            break;
    }
    if (ins)
        location = ins->location;
    if (!(ins = vsir_program_iterator_insert_before_and_move(&it, 1)))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    vsir_instruction_init(ins, &location, VSIR_OP_DCL_CONSTANT_BUFFER);
    vsir_src_operand_init(&ins->declaration.cb.src, VSIR_REGISTER_CONSTBUFFER, VSIR_DATA_F32, 3);
    ins->declaration.cb.src.swizzle = VKD3D_SHADER_NO_SWIZZLE;
    ins->declaration.cb.src.reg.dimension = VSIR_DIMENSION_VEC4;
    ins->declaration.cb.src.reg.idx[0].offset = *id;
    ins->declaration.cb.src.reg.idx[1].offset = cb;
    ins->declaration.cb.src.reg.idx[2].offset = cb;
    ins->declaration.cb.range.first = ins->declaration.cb.range.last = cb;
    ins->declaration.cb.size = size;
    return VKD3D_OK;
}

static bool sm5_replace_input(struct vsir_operand *reg, unsigned int input, unsigned int temp)
{
    bool found = false;
    unsigned int i;

    for (i = 0; i < reg->idx_count; ++i)
    {
        if (reg->idx[i].rel_addr)
            found |= sm5_replace_input(&reg->idx[i].rel_addr->reg, input, temp);
    }
    if (reg->type != VSIR_REGISTER_INPUT || reg->idx_count != 1 || reg->idx[0].rel_addr || reg->idx[0].offset != input)
        return found;
    if (temp != ~0u)
    {
        reg->type = VSIR_REGISTER_TEMP;
        reg->idx[0].offset = temp;
    }
    return true;
}

/* See struct vkd3d_shader_system_value_offset_info. The register that holds the system value is copied to a temp at
 * the start of the program, with the constant added to its component, and the program reads the temp instead. */
static enum vkd3d_result sm5_add_system_value_offset(struct vsir_program *program,
        const struct vkd3d_shader_compile_info *compile_info)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    const struct vkd3d_shader_system_value_offset_info *info;
    bool vertex = program->shader_version.type == VKD3D_SHADER_TYPE_VERTEX, used = false;
    enum vkd3d_shader_sysval_semantic sysval = vertex ? VKD3D_SHADER_SV_INSTANCE_ID : VKD3D_SHADER_SV_PRIMITIVE_ID;
    const struct vsir_signature_element *e = NULL;
    unsigned int i, j, input, component, count = 0, id, temp;
    struct vkd3d_shader_location location = {0};
    struct vkd3d_shader_instruction *ins;
    enum vkd3d_result ret;

    if (!(info = vkd3d_find_struct(compile_info->next, SYSTEM_VALUE_OFFSET_INFO))
            || (!vertex && program->shader_version.type != VKD3D_SHADER_TYPE_PIXEL))
        return VKD3D_OK;
    for (i = 0; i < program->input_signature.element_count; ++i)
    {
        if (program->input_signature.elements[i].sysval_semantic == sysval
                && program->input_signature.elements[i].register_index != UINT_MAX)
            e = &program->input_signature.elements[i];
    }
    if (!e)
        return VKD3D_OK;
    input = e->register_index;
    component = vsir_write_mask_get_component_idx(e->mask);
    for (i = 0; i < program->input_signature.element_count; ++i)
    {
        if (program->input_signature.elements[i].register_index == input)
            ++count;
    }

    temp = program->temp_count;
    for (j = 0; j < 2; ++j)
    {
        for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
        {
            /* Interpolated components of the register. */
            if (vsir_instruction_is_dcl(ins) || ins->opcode == VSIR_OP_EVAL_CENTROID
                    || ins->opcode == VSIR_OP_EVAL_SAMPLE_INDEX || ins->opcode == VSIR_OP_EVAL_SNAPPED)
                continue;
            for (i = 0; i < ins->src_count; ++i)
                used |= sm5_replace_input(&ins->src[i].reg, input, j ? temp : ~0u);
            for (i = 0; i < ins->dst_count; ++i)
                used |= sm5_replace_input(&ins->dst[i].reg, input, j ? temp : ~0u);
        }
        if (!used)
            return VKD3D_OK;
    }
    ++program->temp_count;

    if ((ret = sm5_declare_constant_buffer(program, info->constant_buffer, 1, &id)) < 0)
        return ret;
    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        if (ins->opcode != VSIR_OP_NOP && !vsir_instruction_is_dcl(ins))
            break;
    }
    if (ins)
        location = ins->location;
    if (!(ins = vsir_program_iterator_insert_before_and_move(&it, 1 + count)))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    /* Each element of the register. */
    for (i = 0; i < program->input_signature.element_count; ++i)
    {
        unsigned int mask = program->input_signature.elements[i].mask, first;

        if (program->input_signature.elements[i].register_index != input)
            continue;
        if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_MOV, 1, 1))
            return VKD3D_ERROR_OUT_OF_MEMORY;
        vsir_dst_operand_init_temp_u32(&ins->dst[0], temp);
        ins->dst[0].reg.data_type = VSIR_DATA_F32;
        ins->dst[0].reg.dimension = VSIR_DIMENSION_VEC4;
        ins->dst[0].write_mask = mask;
        vsir_src_operand_init(&ins->src[0], VSIR_REGISTER_INPUT, VSIR_DATA_F32, 1);
        ins->src[0].reg.dimension = VSIR_DIMENSION_VEC4;
        ins->src[0].reg.idx[0].offset = input;
        first = vsir_write_mask_get_component_idx(mask);
        for (j = 0; j < VKD3D_VEC4_SIZE; ++j)
            vsir_swizzle_set_component(&ins->src[0].swizzle, j, mask & (1u << j) ? j : first);
        ins = vsir_program_iterator_next(&it);
    }

    if (!vsir_instruction_init_with_params(program, ins, &location, VSIR_OP_IADD, 1, 2))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    vsir_dst_operand_init_temp_u32(&ins->dst[0], temp);
    ins->dst[0].reg.data_type = VSIR_DATA_I32;
    ins->dst[0].reg.dimension = VSIR_DIMENSION_VEC4;
    ins->dst[0].write_mask = 1u << component;
    vsir_src_operand_init(&ins->src[0], VSIR_REGISTER_INPUT, VSIR_DATA_I32, 1);
    ins->src[0].reg.dimension = VSIR_DIMENSION_VEC4;
    ins->src[0].reg.idx[0].offset = input;
    ins->src[0].swizzle = vkd3d_shader_create_swizzle(component, component, component, component);
    vsir_src_operand_init(&ins->src[1], VSIR_REGISTER_CONSTBUFFER, VSIR_DATA_I32, 3);
    ins->src[1].reg.dimension = VSIR_DIMENSION_VEC4;
    ins->src[1].reg.idx[0].offset = id;
    ins->src[1].reg.idx[1].offset = info->constant_buffer;
    ins->src[1].reg.idx[2].offset = 0;
    ins->src[1].swizzle = vertex ? VKD3D_SHADER_SWIZZLE(X, X, X, X) : VKD3D_SHADER_SWIZZLE(Y, Y, Y, Y);
    return VKD3D_OK;
}

enum vkd3d_result vsir_program_remap_descriptors_for_sm5(struct vsir_program *program,
        const struct vkd3d_shader_compile_info *compile_info, struct vkd3d_shader_message_context *message_context)
{
    const struct vkd3d_shader_interface_info *interface = vkd3d_find_struct(compile_info->next, INTERFACE_INFO);
    enum vkd3d_shader_visibility visibility = sm5_remap_visibility(program->shader_version.type);
    const struct vkd3d_shader_descriptor_index_info *index_info = vkd3d_find_struct(compile_info->next,
            DESCRIPTOR_INDEX_INFO);
    unsigned int key_id = 0, key_register = 0, key_size = 0;
    struct sm5_descriptor_remap *remaps = NULL;
    struct vkd3d_shader_instruction *ins;
    struct vsir_program_iterator it;
    size_t remap_count = 0, remap_capacity = 0, i;
    struct vsir_register_range *range;
    struct vsir_operand *reg;
    enum vkd3d_result ret;

    if (program->shader_version.major == 5 && program->shader_version.minor == 1)
        program->shader_version.minor = 0;

    /* The declarations: a flat register for each range, and one declaration per register. */
    it = vsir_program_iterator(&program->instructions);
    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        const struct vkd3d_shader_resource_binding *binding = NULL;
        enum vkd3d_shader_descriptor_type type;
        unsigned int first, count, base, k;
        bool bound, slot;

        if (!(range = sm5_remap_declaration(ins, &reg)))
            continue;
        /* The range of an index slot is at its register. */
        slot = index_info && range->space == SM5_INDEX_SLOT_SPACE;
        bound = interface && !slot;
        type = sm5_remap_descriptor_type(reg->type);
        first = range->first;
        count = range->last == ~0u ? 1 : range->last - range->first + 1;
        base = first;
        for (i = 0; bound && i < interface->binding_count; ++i)
        {
            const struct vkd3d_shader_resource_binding *b = &interface->bindings[i];

            if (b->type != type || b->register_space != range->space || first < b->register_index
                    || (b->binding.count != ~0u && first + count > b->register_index + b->binding.count)
                    || (b->shader_visibility != VKD3D_SHADER_VISIBILITY_ALL && b->shader_visibility != visibility))
                continue;
            /* The bindings of a SPIR-V module may overlap: an array of descriptors at binding 1 has the
             * registers of bindings 2 and up as well. The binding that starts at the range is its own. */
            if (!binding || b->register_index == first)
                binding = b;
            if (b->register_index == first || compile_info->source_type != VKD3D_SHADER_SOURCE_SPIRV)
                break;
        }
        if (bound && !binding)
        {
            vkd3d_shader_error(message_context, &ins->location, VKD3D_SHADER_ERROR_TPF_INVALID_REGISTER_RANGE,
                    "No binding for descriptor type %#x, space %u, registers %u-%u.",
                    type, range->space, first, first + count - 1);
            vkd3d_free(remaps);
            return VKD3D_ERROR_INVALID_SHADER;
        }
        if (binding)
        {
            base = binding->binding.binding + (first - binding->register_index);
            /* An unbounded range has the descriptors its binding gives it. */
            if (range->last == ~0u && binding->binding.count != ~0u)
                count = binding->binding.count - (first - binding->register_index);
        }

        if (!vkd3d_array_reserve((void **)&remaps, &remap_capacity, remap_count + 1, sizeof(*remaps)))
        {
            vkd3d_free(remaps);
            return VKD3D_ERROR_OUT_OF_MEMORY;
        }
        remaps[remap_count].type = reg->type;
        remaps[remap_count].range_id = reg->idx[0].offset;
        remaps[remap_count].first = first;
        remaps[remap_count].base = base;
        remaps[remap_count].count = count;
        remaps[remap_count].key = ~0u;
        for (i = 0; slot && count > 1 && i < index_info->slot_count; ++i)
        {
            if (index_info->slots[i].descriptor.type != type || index_info->slots[i].slot != first)
                continue;
            remaps[remap_count].key = index_info->slots[i].key;
            key_size = max(key_size, (index_info->slots[i].key + count + 3) / 4);
            break;
        }
        ++remap_count;

        range->first = range->last = base;
        range->space = 0;
        reg->idx[1].offset = base;
        if (count > 1)
        {
            struct vkd3d_shader_instruction copy = *ins;

            if (!vsir_program_iterator_insert_after(&it, count - 1))
            {
                vkd3d_free(remaps);
                return VKD3D_ERROR_OUT_OF_MEMORY;
            }
            for (k = 1; k < count; ++k)
            {
                ins = vsir_program_iterator_next(&it);
                *ins = copy;
                range = sm5_remap_declaration(ins, &reg);
                range->first = range->last = base + k;
                reg->idx[1].offset = base + k;
            }
        }
    }

    /* The operands. Declarations that the writer makes from the program's own fields (filled by the
     * parser) are dropped. */
    it = vsir_program_iterator(&program->instructions);
    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        switch (ins->opcode)
        {
            case VSIR_OP_DCL_THREAD_GROUP:
            case VSIR_OP_DCL_GLOBAL_FLAGS:
            case VSIR_OP_HS_DECLS:
            case VSIR_OP_DCL_INPUT_CONTROL_POINT_COUNT:
            case VSIR_OP_DCL_OUTPUT_CONTROL_POINT_COUNT:
            case VSIR_OP_DCL_TESSELLATOR_DOMAIN:
            case VSIR_OP_DCL_TESSELLATOR_PARTITIONING:
            case VSIR_OP_DCL_TESSELLATOR_OUTPUT_PRIMITIVE:
            case VSIR_OP_DCL_INPUT_PRIMITIVE:
            case VSIR_OP_DCL_OUTPUT_TOPOLOGY:
            case VSIR_OP_DCL_VERTICES_OUT:
                vkd3d_shader_instruction_make_nop(ins);
                continue;
            default:
                break;
        }
        if (sm5_remap_declaration(ins, &reg))
            continue;
        for (i = 0; i < ins->dst_count; ++i)
            sm5_remap_operand(&ins->dst[i].reg, remaps, remap_count);
        for (i = 0; i < ins->src_count; ++i)
            sm5_remap_operand(&ins->src[i].reg, remaps, remap_count);
    }

    if ((ret = sm5_add_system_value_offset(program, compile_info)) >= 0 && key_size)
    {
        key_register = index_info->window_constant_buffer;
        ret = sm5_declare_constant_buffer(program, key_register, key_size, &key_id);
    }
    if (ret >= 0)
        ret = sm5_lower_descriptor_indexing(program, remaps, remap_count, key_id, key_register, message_context);
    vkd3d_free(remaps);
    return ret;
}

/* WINESKIN: descriptor indices that are pure functions of values the caller has: literals, constant buffers
 * at constant addresses and, with VKD3D_SHADER_DESCRIPTOR_INDEX_INPUTS, constant pixel shader inputs or a
 * vertex shader's inputs, instance ID and vertex ID (struct vkd3d_shader_descriptor_index_info). The program
 * is the parser's: the SSA values and blocks of DXIL, or the temps and structured control flow of 4.x/5.x
 * bytecode.
 *
 * The analysis walks the instructions once, in order, and gives each register component the expression it
 * holds, or none. An SSA value has one definition, which dominates its uses. A temp has the expression of its
 * last definition; where control flow joins it keeps it only if all paths agree, and a loop or switch takes it
 * away from every temp written inside, on entry, at each case, and at the end. */

#define SM5_INDEX_BUCKET_COUNT 256

/* Nodes and expressions are named by their index plus one; 0 is an unknown expression. */
struct sm5_index_node
{
    struct vkd3d_shader_index_node node;
    unsigned int next;
};

/* A declared range of descriptors. */
struct sm5_index_range
{
    enum vsir_register_type type;
    unsigned int id;
    struct vsir_register_range range;
    /* An access has an unknown index: the range needs a register for each descriptor. */
    bool elements;
    /* All accesses go through those registers. */
    bool elements_only;
    bool written;
    bool may_alias;
};

/* An operand that names a descriptor of an array. */
struct sm5_index_access
{
    struct vsir_operand *reg;
    unsigned int range;
    unsigned int value;
    /* Index of the slot plus one, or 0. */
    unsigned int slot;
    /* sm5_lower_index_window() can lower it. */
    bool window;
};

struct sm5_index_slot
{
    unsigned int range;
    unsigned int value;
};

struct sm5_index_output
{
    unsigned int value;
    unsigned int write_count;
    unsigned int block;
};

struct sm5_index_frame
{
    enum vkd3d_shader_opcode opcode;
    /* The instruction that opens the frame. */
    size_t start;
    /* Of an IF: the state at its start and at the end of its first branch. */
    unsigned int *entry, *first_exit;
};

struct sm5_index_analysis
{
    struct vsir_program *program;
    const struct vkd3d_shader_descriptor_index_info *info;
    unsigned int flags;
    bool out_of_memory;

    struct sm5_index_node *nodes;
    size_t node_count, node_capacity;
    unsigned int buckets[SM5_INDEX_BUCKET_COUNT];

    struct sm5_index_range *ranges;
    size_t range_count, range_capacity;
    struct sm5_index_access *accesses;
    size_t access_count, access_capacity;
    struct sm5_index_slot *slots;
    size_t slot_count, slot_capacity;

    /* The expressions of the SSA values of a program in blocks. */
    unsigned int *ssas;
    /* The expressions of the temps and then the output registers of a structured program. */
    unsigned int *values;
    size_t value_count;
    unsigned int temp_count;
    struct sm5_index_frame *frames;
    size_t frame_count, frame_capacity;

    /* The outputs of a vertex shader: what they hold wherever it returns, or, in a program in blocks, the
     * only write to each. */
    struct sm5_index_output outputs[MAX_REG_OUTPUT * VKD3D_VEC4_SIZE];
    unsigned int return_count, return_block;
};

static uint32_t sm5_index_float_to_u32(uint32_t bits)
{
    union { uint32_t u; float f; } v = {bits};

    if (!(v.f > 0.0f))
        return 0;
    return v.f >= 4294967296.0f ? ~0u : (uint32_t)v.f;
}

static uint32_t sm5_index_float_to_i32(uint32_t bits)
{
    union { uint32_t u; float f; } v = {bits};

    if (v.f != v.f)
        return 0;
    if (v.f >= 2147483648.0f)
        return INT32_MAX;
    return v.f <= -2147483648.0f ? 0x80000000u : (uint32_t)(int32_t)v.f;
}

static uint32_t sm5_index_float_bits(float f)
{
    union { float f; uint32_t u; } v = {f};

    return v.u;
}

static unsigned int vsir_index_op_operand_count(enum vkd3d_shader_index_op op)
{
    switch (op)
    {
        case VKD3D_SHADER_INDEX_OP_LITERAL:
        case VKD3D_SHADER_INDEX_OP_CBV:
        case VKD3D_SHADER_INDEX_OP_INPUT:
        case VKD3D_SHADER_INDEX_OP_INSTANCE_ID:
        case VKD3D_SHADER_INDEX_OP_VERTEX_ID:
            return 0;
        case VKD3D_SHADER_INDEX_OP_NEG:
        case VKD3D_SHADER_INDEX_OP_NOT:
        case VKD3D_SHADER_INDEX_OP_FTOI:
        case VKD3D_SHADER_INDEX_OP_FTOU:
        case VKD3D_SHADER_INDEX_OP_ITOF:
        case VKD3D_SHADER_INDEX_OP_UTOF:
            return 1;
        case VKD3D_SHADER_INDEX_OP_UBFE:
        case VKD3D_SHADER_INDEX_OP_IBFE:
        case VKD3D_SHADER_INDEX_OP_SELECT:
            return 3;
        case VKD3D_SHADER_INDEX_OP_BFI:
            return 4;
        default:
            return 2;
    }
}

static uint32_t vsir_index_op_evaluate(enum vkd3d_shader_index_op op, const uint32_t *v)
{
    uint32_t width, offset, mask;

    switch (op)
    {
        case VKD3D_SHADER_INDEX_OP_ADD: return v[0] + v[1];
        case VKD3D_SHADER_INDEX_OP_MUL: return v[0] * v[1];
        case VKD3D_SHADER_INDEX_OP_NEG: return 0u - v[0];
        case VKD3D_SHADER_INDEX_OP_AND: return v[0] & v[1];
        case VKD3D_SHADER_INDEX_OP_OR: return v[0] | v[1];
        case VKD3D_SHADER_INDEX_OP_XOR: return v[0] ^ v[1];
        case VKD3D_SHADER_INDEX_OP_NOT: return ~v[0];
        case VKD3D_SHADER_INDEX_OP_SHL: return v[0] << (v[1] & 31);
        case VKD3D_SHADER_INDEX_OP_USHR: return v[0] >> (v[1] & 31);
        case VKD3D_SHADER_INDEX_OP_ISHR: return (int32_t)v[0] >> (v[1] & 31);
        case VKD3D_SHADER_INDEX_OP_IMIN: return min((int32_t)v[0], (int32_t)v[1]);
        case VKD3D_SHADER_INDEX_OP_IMAX: return max((int32_t)v[0], (int32_t)v[1]);
        case VKD3D_SHADER_INDEX_OP_UMIN: return min(v[0], v[1]);
        case VKD3D_SHADER_INDEX_OP_UMAX: return max(v[0], v[1]);
        case VKD3D_SHADER_INDEX_OP_EQ: return v[0] == v[1] ? ~0u : 0;
        case VKD3D_SHADER_INDEX_OP_NE: return v[0] != v[1] ? ~0u : 0;
        case VKD3D_SHADER_INDEX_OP_ILT: return (int32_t)v[0] < (int32_t)v[1] ? ~0u : 0;
        case VKD3D_SHADER_INDEX_OP_IGE: return (int32_t)v[0] >= (int32_t)v[1] ? ~0u : 0;
        case VKD3D_SHADER_INDEX_OP_ULT: return v[0] < v[1] ? ~0u : 0;
        case VKD3D_SHADER_INDEX_OP_UGE: return v[0] >= v[1] ? ~0u : 0;
        case VKD3D_SHADER_INDEX_OP_SELECT: return v[0] ? v[1] : v[2];
        case VKD3D_SHADER_INDEX_OP_FTOI: return sm5_index_float_to_i32(v[0]);
        case VKD3D_SHADER_INDEX_OP_FTOU: return sm5_index_float_to_u32(v[0]);
        case VKD3D_SHADER_INDEX_OP_ITOF: return sm5_index_float_bits((int32_t)v[0]);
        case VKD3D_SHADER_INDEX_OP_UTOF: return sm5_index_float_bits(v[0]);

        case VKD3D_SHADER_INDEX_OP_UBFE:
        case VKD3D_SHADER_INDEX_OP_IBFE:
            width = v[0] & 31;
            offset = v[1] & 31;
            if (!width)
                return 0;
            mask = width + offset < 32 ? v[2] << (32 - width - offset) : v[2];
            offset = width + offset < 32 ? 32 - width : offset;
            return op == VKD3D_SHADER_INDEX_OP_UBFE ? mask >> offset : (uint32_t)((int32_t)mask >> offset);

        case VKD3D_SHADER_INDEX_OP_BFI:
            width = v[0] & 31;
            offset = v[1] & 31;
            mask = ((1u << width) - 1) << offset;
            return ((v[2] << offset) & mask) | (v[3] & ~mask);

        default:
            return 0;
    }
}

void vkd3d_shader_evaluate_index_nodes(const struct vkd3d_shader_index_node *nodes,
        unsigned int node_count, uint32_t *values, unsigned int flags)
{
    unsigned int i, j, count;
    uint32_t operands[4];

    for (i = 0; i < node_count; ++i)
    {
        if ((nodes[i].flags & flags) != flags)
            continue;
        if (nodes[i].op == VKD3D_SHADER_INDEX_OP_LITERAL)
            values[i] = nodes[i].u.literal;
        else if ((count = vsir_index_op_operand_count(nodes[i].op)))
        {
            for (j = 0; j < count; ++j)
                operands[j] = values[nodes[i].u.operands[j]];
            values[i] = vsir_index_op_evaluate(nodes[i].op, operands);
        }
    }
}

static const struct vkd3d_shader_index_node *sm5_index_get_node(const struct sm5_index_analysis *a,
        unsigned int value)
{
    return &a->nodes[value - 1].node;
}

static bool sm5_index_is_literal(const struct sm5_index_analysis *a, unsigned int value)
{
    return sm5_index_get_node(a, value)->op == VKD3D_SHADER_INDEX_OP_LITERAL;
}

/* The expression of a node whose unused members are zero. */
static unsigned int sm5_index_add_node(struct sm5_index_analysis *a, const struct vkd3d_shader_index_node *node)
{
    const uint32_t *words = (const uint32_t *)node;
    unsigned int hash = 0, i, value;

    for (i = 0; i < sizeof(*node) / sizeof(*words); ++i)
        hash = (hash ^ words[i]) * 0x9e3779b1u;
    hash >>= 24;

    for (value = a->buckets[hash]; value; value = a->nodes[value - 1].next)
    {
        if (!memcmp(&a->nodes[value - 1].node, node, sizeof(*node)))
            return value;
    }
    if (!vkd3d_array_reserve((void **)&a->nodes, &a->node_capacity, a->node_count + 1, sizeof(*a->nodes)))
    {
        a->out_of_memory = true;
        return 0;
    }
    a->nodes[a->node_count].node = *node;
    a->nodes[a->node_count].next = a->buckets[hash];
    return a->buckets[hash] = ++a->node_count;
}

static unsigned int sm5_index_literal(struct sm5_index_analysis *a, uint32_t literal)
{
    struct vkd3d_shader_index_node node;

    memset(&node, 0, sizeof(node));
    node.op = VKD3D_SHADER_INDEX_OP_LITERAL;
    node.u.literal = literal;
    return sm5_index_add_node(a, &node);
}

static unsigned int sm5_index_operation(struct sm5_index_analysis *a, enum vkd3d_shader_index_op op,
        unsigned int v0, unsigned int v1, unsigned int v2, unsigned int v3)
{
    unsigned int count = vsir_index_op_operand_count(op), i, literal_count = 0;
    const struct vkd3d_shader_index_node *node;
    struct vkd3d_shader_index_node new_node;
    unsigned int values[] = {v0, v1, v2, v3};
    uint32_t operands[4] = {0}, literal;

    for (i = 0; i < count; ++i)
    {
        if (!values[i])
            return 0;
        node = sm5_index_get_node(a, values[i]);
        if (node->op == VKD3D_SHADER_INDEX_OP_LITERAL)
        {
            operands[i] = node->u.literal;
            ++literal_count;
        }
    }
    if (literal_count == count)
        return sm5_index_literal(a, vsir_index_op_evaluate(op, operands));

    /* The operands of a commutative operation have one order, a literal last. */
    switch (op)
    {
        case VKD3D_SHADER_INDEX_OP_ADD:
        case VKD3D_SHADER_INDEX_OP_MUL:
        case VKD3D_SHADER_INDEX_OP_AND:
        case VKD3D_SHADER_INDEX_OP_OR:
        case VKD3D_SHADER_INDEX_OP_XOR:
        case VKD3D_SHADER_INDEX_OP_IMIN:
        case VKD3D_SHADER_INDEX_OP_IMAX:
        case VKD3D_SHADER_INDEX_OP_UMIN:
        case VKD3D_SHADER_INDEX_OP_UMAX:
        case VKD3D_SHADER_INDEX_OP_EQ:
        case VKD3D_SHADER_INDEX_OP_NE:
            if (sm5_index_is_literal(a, values[0]) || (!literal_count && values[0] > values[1]))
            {
                i = values[0];
                values[0] = values[1];
                values[1] = i;
            }
            break;
        default:
            break;
    }

    if (count == 2 && sm5_index_is_literal(a, values[1]))
    {
        literal = sm5_index_get_node(a, values[1])->u.literal;
        node = sm5_index_get_node(a, values[0]);
        if (op == VKD3D_SHADER_INDEX_OP_ADD && node->op == VKD3D_SHADER_INDEX_OP_ADD
                && sm5_index_is_literal(a, node->u.operands[1] + 1))
        {
            values[0] = node->u.operands[0] + 1;
            literal += sm5_index_get_node(a, node->u.operands[1] + 1)->u.literal;
            if (!(values[1] = sm5_index_literal(a, literal)))
                return 0;
        }
        if (!literal && (op == VKD3D_SHADER_INDEX_OP_ADD || op == VKD3D_SHADER_INDEX_OP_OR
                || op == VKD3D_SHADER_INDEX_OP_XOR || op == VKD3D_SHADER_INDEX_OP_SHL
                || op == VKD3D_SHADER_INDEX_OP_USHR || op == VKD3D_SHADER_INDEX_OP_ISHR))
            return values[0];
        if (literal == ~0u && op == VKD3D_SHADER_INDEX_OP_AND)
            return values[0];
    }

    memset(&new_node, 0, sizeof(new_node));
    new_node.op = op;
    for (i = 0; i < count; ++i)
    {
        new_node.flags |= sm5_index_get_node(a, values[i])->flags;
        new_node.u.operands[i] = values[i] - 1;
    }
    return sm5_index_add_node(a, &new_node);
}

static struct sm5_index_range *sm5_index_find_range(const struct sm5_index_analysis *a,
        const struct vsir_operand *reg)
{
    size_t i;

    for (i = 0; i < a->range_count; ++i)
    {
        if (a->ranges[i].type == reg->type && a->ranges[i].id == reg->idx[0].offset)
            return &a->ranges[i];
    }
    return NULL;
}

/* 32-bit values and the booleans of DXIL, which are ~0u or 0 in expressions. */
static bool sm5_index_has_value(const struct vsir_operand *reg)
{
    if (reg->precision != VKD3D_SHADER_REGISTER_PRECISION_DEFAULT)
        return false;
    return reg->data_type == VSIR_DATA_BOOL || reg->data_type == VSIR_DATA_F32
            || reg->data_type == VSIR_DATA_I32 || reg->data_type == VSIR_DATA_U32;
}

static unsigned int sm5_index_source(struct sm5_index_analysis *a, const struct vsir_src_operand *src,
        unsigned int lane);

/* The expression of a register index. */
static unsigned int sm5_index_address(struct sm5_index_analysis *a, const struct vsir_register_index *idx)
{
    unsigned int value = sm5_index_literal(a, idx->offset);

    if (!idx->rel_addr)
        return value;
    return sm5_index_operation(a, VKD3D_SHADER_INDEX_OP_ADD, sm5_index_source(a, idx->rel_addr, 0), value, 0, 0);
}

static unsigned int sm5_index_constant_buffer(struct sm5_index_analysis *a,
        const struct vsir_operand *reg, unsigned int component)
{
    struct vkd3d_shader_index_node node;
    const struct sm5_index_range *range;
    unsigned int buffer, offset;

    if (reg->idx_count != 3 || !(range = sm5_index_find_range(a, reg)))
        return 0;
    if (!(buffer = sm5_index_address(a, &reg->idx[1])) || !sm5_index_is_literal(a, buffer)
            || !(offset = sm5_index_address(a, &reg->idx[2])) || !sm5_index_is_literal(a, offset))
        return 0;
    memset(&node, 0, sizeof(node));
    node.op = VKD3D_SHADER_INDEX_OP_CBV;
    node.u.cbv.register_space = range->range.space;
    node.u.cbv.register_index = sm5_index_get_node(a, buffer)->u.literal;
    node.u.cbv.offset = sm5_index_get_node(a, offset)->u.literal;
    node.u.cbv.component = component;
    return sm5_index_add_node(a, &node);
}

/* The signature component that an I/O operand names. The component of a source operand is relative to the
 * element's first one in DXIL; that of a destination is the register's. */
static const struct vsir_signature_element *sm5_index_signature_component(const struct sm5_index_analysis *a,
        const struct vsir_signature *signature, const struct vsir_operand *reg, unsigned int component,
        bool relative, struct vkd3d_shader_index_io *io)
{
    const struct vsir_signature_element *e;
    unsigned int i, row = 0;

    for (i = 0; i < reg->idx_count; ++i)
    {
        if (reg->idx[i].rel_addr)
            return NULL;
    }
    if (a->program->normalisation_level == VSIR_NORMALISED_SM6)
    {
        if (!reg->idx_count || reg->idx_count > 2
                || reg->idx[reg->idx_count - 1].offset >= signature->element_count)
            return NULL;
        e = &signature->elements[reg->idx[reg->idx_count - 1].offset];
        if (reg->idx_count == 2)
            row = reg->idx[0].offset;
        if (relative && e->mask)
            component += vsir_write_mask_get_component_idx(e->mask);
    }
    else
    {
        if (reg->idx_count != 1
                || !(e = vsir_signature_find_element_for_reg(signature, reg->idx[0].offset, 1u << component)))
            return NULL;
        row = reg->idx[0].offset - e->register_index;
    }
    if (component >= VKD3D_VEC4_SIZE || !(e->mask & (1u << component)) || row >= e->register_count
            || e->register_index == UINT_MAX || e->min_precision != VKD3D_SHADER_MINIMUM_PRECISION_NONE)
        return NULL;

    for (i = 0, io->element = row; &signature->elements[i] != e; ++i)
        io->element += signature->elements[i].register_count;
    io->register_index = e->register_index + row;
    io->component = component;
    return e;
}

static unsigned int sm5_index_input(struct sm5_index_analysis *a, const struct vsir_operand *reg,
        unsigned int component)
{
    enum vkd3d_shader_type type = a->program->shader_version.type;
    const struct vsir_signature_element *e;
    struct vkd3d_shader_index_node node;

    if (!(a->flags & VKD3D_SHADER_DESCRIPTOR_INDEX_INPUTS))
        return 0;
    if (type != VKD3D_SHADER_TYPE_VERTEX && type != VKD3D_SHADER_TYPE_PIXEL)
        return 0;

    memset(&node, 0, sizeof(node));
    node.op = VKD3D_SHADER_INDEX_OP_INPUT;
    node.flags = VKD3D_SHADER_INDEX_NODE_FLAG_INPUTS;
    if (!(e = sm5_index_signature_component(a, &a->program->input_signature, reg, component, true, &node.u.io)))
        return 0;
    if (a->flags & VKD3D_SHADER_DESCRIPTOR_INDEX_INPUT_MASKS
            && (node.u.io.register_index >= ARRAY_SIZE(a->info->input_masks)
            || !(a->info->input_masks[node.u.io.register_index] & (1u << node.u.io.component))))
        return 0;

    if (type == VKD3D_SHADER_TYPE_VERTEX && (e->sysval_semantic == VKD3D_SHADER_SV_INSTANCE_ID
            || e->sysval_semantic == VKD3D_SHADER_SV_VERTEX_ID))
    {
        memset(&node.u, 0, sizeof(node.u));
        node.op = e->sysval_semantic == VKD3D_SHADER_SV_INSTANCE_ID
                ? VKD3D_SHADER_INDEX_OP_INSTANCE_ID : VKD3D_SHADER_INDEX_OP_VERTEX_ID;
        return sm5_index_add_node(a, &node);
    }
    if (e->sysval_semantic != VKD3D_SHADER_SV_NONE)
        return 0;
    if (type == VKD3D_SHADER_TYPE_PIXEL && e->interpolation_mode != VKD3DSIM_CONSTANT)
        return 0;
    return sm5_index_add_node(a, &node);
}

static unsigned int sm5_index_source(struct sm5_index_analysis *a, const struct vsir_src_operand *src,
        unsigned int lane)
{
    unsigned int component = vsir_swizzle_get_component(src->swizzle, lane), value = 0;
    const struct vsir_operand *reg = &src->reg;
    uint32_t literal;

    if (!sm5_index_has_value(reg))
        return 0;

    switch (reg->type)
    {
        case VSIR_REGISTER_IMMCONST:
            literal = reg->u.immconst_u32[reg->dimension == VSIR_DIMENSION_VEC4 ? component : 0];
            if (reg->data_type == VSIR_DATA_BOOL)
                literal = literal ? ~0u : 0;
            value = sm5_index_literal(a, literal);
            break;

        case VSIR_REGISTER_CONSTBUFFER:
            value = sm5_index_constant_buffer(a, reg, component);
            break;

        case VSIR_REGISTER_INPUT:
            value = sm5_index_input(a, reg, component);
            break;

        case VSIR_REGISTER_SSA:
            if (a->ssas && reg->idx[0].offset < a->program->ssa_count)
                value = a->ssas[reg->idx[0].offset * VKD3D_VEC4_SIZE + component];
            break;

        case VSIR_REGISTER_TEMP:
            if (a->values && reg->idx[0].offset < a->temp_count)
                value = a->values[reg->idx[0].offset * VKD3D_VEC4_SIZE + component];
            break;

        default:
            break;
    }

    if (src->modifiers == VKD3DSPSM_NONE)
        return value;
    if (src->modifiers == VKD3DSPSM_NEG && (reg->data_type == VSIR_DATA_I32 || reg->data_type == VSIR_DATA_U32))
        return sm5_index_operation(a, VKD3D_SHADER_INDEX_OP_NEG, value, 0, 0, 0);
    return 0;
}

/* The expression of a component that an instruction writes. */
static unsigned int sm5_index_result(struct sm5_index_analysis *a, const struct vkd3d_shader_instruction *ins,
        unsigned int dst_idx, unsigned int lane)
{
    const struct vsir_dst_operand *dst = &ins->dst[dst_idx];
    bool bool_src = false, bool_dst = dst->reg.data_type == VSIR_DATA_BOOL;
    unsigned int v[4] = {0}, i;

    if (ins->predicate || dst->modifiers || dst->shift || !sm5_index_has_value(&dst->reg)
            || ins->src_count > ARRAY_SIZE(v))
        return 0;

    switch (ins->opcode)
    {
        case VSIR_OP_AND:
        case VSIR_OP_BFI:
        case VSIR_OP_FTOI:
        case VSIR_OP_FTOU:
        case VSIR_OP_IADD:
        case VSIR_OP_IBFE:
        case VSIR_OP_IEQ:
        case VSIR_OP_IGE:
        case VSIR_OP_ILT:
        case VSIR_OP_IMAD:
        case VSIR_OP_IMAX:
        case VSIR_OP_IMIN:
        case VSIR_OP_IMUL:
        case VSIR_OP_IMUL_LOW:
        case VSIR_OP_INE:
        case VSIR_OP_INEG:
        case VSIR_OP_ISHL:
        case VSIR_OP_ISHR:
        case VSIR_OP_ITOF:
        case VSIR_OP_ITOI:
        case VSIR_OP_MOV:
        case VSIR_OP_MOVC:
        case VSIR_OP_NOT:
        case VSIR_OP_OR:
        case VSIR_OP_UBFE:
        case VSIR_OP_UGE:
        case VSIR_OP_ULT:
        case VSIR_OP_UMAX:
        case VSIR_OP_UMIN:
        case VSIR_OP_UMUL:
        case VSIR_OP_USHR:
        case VSIR_OP_UTOF:
        case VSIR_OP_UTOU:
        case VSIR_OP_XOR:
            break;
        default:
            return 0;
    }

    for (i = 0; i < ins->src_count; ++i)
    {
        bool_src |= ins->src[i].reg.data_type == VSIR_DATA_BOOL;
        if (!(v[i] = sm5_index_source(a, &ins->src[i], lane)))
            return 0;
    }

    /* Operations on the booleans of DXIL that ~0u and 0 are right for. */
    switch (ins->opcode)
    {
        case VSIR_OP_AND:
        case VSIR_OP_MOV:
        case VSIR_OP_NOT:
        case VSIR_OP_OR:
        case VSIR_OP_XOR:
            if (bool_src != bool_dst)
                return 0;
            break;
        case VSIR_OP_IEQ:
        case VSIR_OP_INE:
        case VSIR_OP_ITOF:
        case VSIR_OP_ITOI:
        case VSIR_OP_MOVC:
        case VSIR_OP_UTOF:
        case VSIR_OP_UTOU:
            break;
        default:
            if (bool_src)
                return 0;
            break;
    }

#define SM5_INDEX_OP(op) sm5_index_operation(a, VKD3D_SHADER_INDEX_OP_##op, v[0], v[1], v[2], v[3])
    switch (ins->opcode)
    {
        case VSIR_OP_MOV: return v[0];
        case VSIR_OP_AND: return SM5_INDEX_OP(AND);
        case VSIR_OP_OR: return SM5_INDEX_OP(OR);
        case VSIR_OP_XOR: return SM5_INDEX_OP(XOR);
        case VSIR_OP_NOT: return SM5_INDEX_OP(NOT);
        case VSIR_OP_IADD: return SM5_INDEX_OP(ADD);
        case VSIR_OP_INEG: return SM5_INDEX_OP(NEG);
        case VSIR_OP_IMUL_LOW: return SM5_INDEX_OP(MUL);
        case VSIR_OP_ISHL: return SM5_INDEX_OP(SHL);
        case VSIR_OP_ISHR: return SM5_INDEX_OP(ISHR);
        case VSIR_OP_USHR: return SM5_INDEX_OP(USHR);
        case VSIR_OP_UBFE: return SM5_INDEX_OP(UBFE);
        case VSIR_OP_IBFE: return SM5_INDEX_OP(IBFE);
        case VSIR_OP_BFI: return SM5_INDEX_OP(BFI);
        case VSIR_OP_IMIN: return SM5_INDEX_OP(IMIN);
        case VSIR_OP_IMAX: return SM5_INDEX_OP(IMAX);
        case VSIR_OP_UMIN: return SM5_INDEX_OP(UMIN);
        case VSIR_OP_UMAX: return SM5_INDEX_OP(UMAX);
        case VSIR_OP_IEQ: return SM5_INDEX_OP(EQ);
        case VSIR_OP_INE: return SM5_INDEX_OP(NE);
        case VSIR_OP_ILT: return SM5_INDEX_OP(ILT);
        case VSIR_OP_IGE: return SM5_INDEX_OP(IGE);
        case VSIR_OP_ULT: return SM5_INDEX_OP(ULT);
        case VSIR_OP_UGE: return SM5_INDEX_OP(UGE);
        case VSIR_OP_MOVC: return SM5_INDEX_OP(SELECT);
        case VSIR_OP_FTOI: return SM5_INDEX_OP(FTOI);
        case VSIR_OP_FTOU: return SM5_INDEX_OP(FTOU);
        case VSIR_OP_ITOF: return SM5_INDEX_OP(ITOF);

        case VSIR_OP_IMUL:
        case VSIR_OP_UMUL:
            /* The high half is the first result. */
            return dst_idx == 1 ? SM5_INDEX_OP(MUL) : 0;

        case VSIR_OP_IMAD:
            v[0] = SM5_INDEX_OP(MUL);
            return sm5_index_operation(a, VKD3D_SHADER_INDEX_OP_ADD, v[0], v[2], 0, 0);

        case VSIR_OP_UTOF:
            if (bool_src)
                v[0] = sm5_index_operation(a, VKD3D_SHADER_INDEX_OP_AND, v[0], sm5_index_literal(a, 1), 0, 0);
            return SM5_INDEX_OP(UTOF);

        case VSIR_OP_ITOI:
        case VSIR_OP_UTOU:
            if (bool_src == bool_dst || (bool_src && ins->opcode == VSIR_OP_ITOI))
                return v[0];
            v[0] = sm5_index_operation(a, VKD3D_SHADER_INDEX_OP_AND, v[0], sm5_index_literal(a, 1), 0, 0);
            return bool_src ? v[0]
                    : sm5_index_operation(a, VKD3D_SHADER_INDEX_OP_NE, v[0], sm5_index_literal(a, 0), 0, 0);

        default:
            return 0;
    }
#undef SM5_INDEX_OP
}

static bool sm5_index_is_uav_read(const struct vkd3d_shader_instruction *ins)
{
    switch (ins->opcode)
    {
        case VSIR_OP_BUFINFO:
        case VSIR_OP_LD_RAW:
        case VSIR_OP_LD_RAW_S:
        case VSIR_OP_LD_STRUCTURED:
        case VSIR_OP_LD_STRUCTURED_S:
        case VSIR_OP_LD_UAV_TYPED:
        case VSIR_OP_LD_UAV_TYPED_S:
        case VSIR_OP_RESINFO:
            return true;
        default:
            return false;
    }
}

/* Records the accesses to descriptor arrays in an operand and in its relative addresses. "operand": it is a source
 * operand of the instruction. */
static bool sm5_index_add_accesses(struct sm5_index_analysis *a, const struct vkd3d_shader_instruction *ins,
        struct vsir_operand *reg, bool operand)
{
    struct sm5_index_access *access;
    struct sm5_index_range *range;
    unsigned int i, value;

    for (i = 0; i < reg->idx_count; ++i)
    {
        if (reg->idx[i].rel_addr && !sm5_index_add_accesses(a, ins, &reg->idx[i].rel_addr->reg, false))
            return false;
    }
    if (sm5_remap_descriptor_type(reg->type) == VKD3D_SHADER_DESCRIPTOR_TYPE_FORCE_32BIT || reg->idx_count < 2
            || !(range = sm5_index_find_range(a, reg)) || range->range.first == range->range.last)
        return true;

    value = sm5_index_address(a, &reg->idx[1]);

    if (!vkd3d_array_reserve((void **)&a->accesses, &a->access_capacity, a->access_count + 1, sizeof(*a->accesses)))
        return false;
    access = &a->accesses[a->access_count++];
    access->reg = reg;
    access->range = range - a->ranges;
    access->value = value;
    access->slot = 0;
    access->window = operand && reg->idx[1].rel_addr && reg->type != VSIR_REGISTER_UAV
            && (reg->type == VSIR_REGISTER_CONSTBUFFER || ins->dst_count == 1);

    if (!value)
        range->elements = true;
    if (reg->type == VSIR_REGISTER_UAV && !sm5_index_is_uav_read(ins))
        range->written = true;
    return !a->out_of_memory;
}

/* The place of an output register's component in a->values, or of its expression in a->outputs. */
static bool sm5_index_output_component(const struct sm5_index_analysis *a, const struct vsir_operand *reg,
        unsigned int component, unsigned int *idx)
{
    struct vkd3d_shader_index_io io;

    if (!sm5_index_signature_component(a, &a->program->output_signature, reg, component, false, &io)
            || io.register_index >= MAX_REG_OUTPUT)
        return false;
    *idx = io.register_index * VKD3D_VEC4_SIZE + io.component;
    return true;
}

static bool sm5_index_is_indirect(const struct vsir_operand *reg)
{
    unsigned int i;

    for (i = 0; i < reg->idx_count; ++i)
    {
        if (reg->idx[i].rel_addr)
            return true;
    }
    return false;
}

/* Gives what an instruction writes its expressions, or takes them away without "known". */
static void sm5_index_write(struct sm5_index_analysis *a, const struct vkd3d_shader_instruction *ins,
        unsigned int block, bool known)
{
    unsigned int values[2][VKD3D_VEC4_SIZE] = {0}, i, j, idx;
    const struct vsir_dst_operand *dst;

    for (i = 0; known && i < ins->dst_count && i < ARRAY_SIZE(values); ++i)
    {
        for (j = 0; j < VKD3D_VEC4_SIZE; ++j)
        {
            if (ins->dst[i].write_mask & (1u << j))
                values[i][j] = sm5_index_result(a, ins, i, j);
        }
    }

    for (i = 0; i < ins->dst_count; ++i)
    {
        dst = &ins->dst[i];

        if (dst->reg.type == VSIR_REGISTER_OUTPUT && sm5_index_is_indirect(&dst->reg))
        {
            /* Any output. */
            for (j = 0; j < ARRAY_SIZE(a->outputs); ++j)
            {
                if (a->values)
                    a->values[a->temp_count * VKD3D_VEC4_SIZE + j] = 0;
                else
                    a->outputs[j].write_count += 2;
            }
            continue;
        }

        for (j = 0; j < VKD3D_VEC4_SIZE; ++j)
        {
            if (!(dst->write_mask & (1u << j)))
                continue;
            switch (dst->reg.type)
            {
                case VSIR_REGISTER_SSA:
                    if (a->ssas && dst->reg.idx[0].offset < a->program->ssa_count)
                        a->ssas[dst->reg.idx[0].offset * VKD3D_VEC4_SIZE + j]
                                = i < ARRAY_SIZE(values) ? values[i][j] : 0;
                    break;

                case VSIR_REGISTER_TEMP:
                    if (a->values && dst->reg.idx[0].offset < a->temp_count)
                        a->values[dst->reg.idx[0].offset * VKD3D_VEC4_SIZE + j]
                                = i < ARRAY_SIZE(values) ? values[i][j] : 0;
                    break;

                case VSIR_REGISTER_OUTPUT:
                    if (!sm5_index_output_component(a, &dst->reg, j, &idx))
                        break;
                    if (a->values)
                    {
                        a->values[a->temp_count * VKD3D_VEC4_SIZE + idx] = i < ARRAY_SIZE(values) ? values[i][j] : 0;
                    }
                    else
                    {
                        a->outputs[idx].value = i < ARRAY_SIZE(values) ? values[i][j] : 0;
                        ++a->outputs[idx].write_count;
                        a->outputs[idx].block = block;
                    }
                    break;

                default:
                    break;
            }
        }
    }
}

/* Takes the expressions away from everything written between a LOOP or SWITCH and its end. */
static void sm5_index_forget_written(struct sm5_index_analysis *a, size_t start)
{
    const struct vkd3d_shader_instruction_array *instructions = &a->program->instructions;
    enum vkd3d_shader_opcode open = instructions->elements[start].opcode;
    enum vkd3d_shader_opcode close = open == VSIR_OP_LOOP ? VSIR_OP_ENDLOOP : VSIR_OP_ENDSWITCH;
    unsigned int depth = 0;
    size_t i;

    for (i = start; i < instructions->count; ++i)
    {
        const struct vkd3d_shader_instruction *ins = &instructions->elements[i];

        if (ins->opcode == open)
            ++depth;
        else if (ins->opcode == close && !--depth)
            break;
        else if (!vsir_instruction_is_dcl(ins))
            sm5_index_write(a, ins, 0, false);
    }
}

static void sm5_index_join(struct sm5_index_analysis *a, const unsigned int *other)
{
    size_t i;

    for (i = 0; i < a->value_count; ++i)
    {
        if (a->values[i] != other[i])
            a->values[i] = 0;
    }
}

static void sm5_index_pop_frame(struct sm5_index_analysis *a)
{
    struct sm5_index_frame *frame = &a->frames[--a->frame_count];

    vkd3d_free(frame->entry);
    vkd3d_free(frame->first_exit);
}

/* The state after an instruction of structured control flow. */
static enum vkd3d_result sm5_index_control_flow(struct sm5_index_analysis *a,
        const struct vkd3d_shader_instruction *ins, size_t ins_idx)
{
    size_t size = a->value_count * sizeof(*a->values);
    struct sm5_index_frame *frame = a->frame_count ? &a->frames[a->frame_count - 1] : NULL;

    switch (ins->opcode)
    {
        case VSIR_OP_IF:
        case VSIR_OP_LOOP:
        case VSIR_OP_SWITCH:
            if (!vkd3d_array_reserve((void **)&a->frames, &a->frame_capacity, a->frame_count + 1, sizeof(*a->frames)))
                return VKD3D_ERROR_OUT_OF_MEMORY;
            frame = &a->frames[a->frame_count];
            memset(frame, 0, sizeof(*frame));
            frame->opcode = ins->opcode;
            frame->start = ins_idx;
            ++a->frame_count;
            if (ins->opcode == VSIR_OP_IF)
            {
                if (!(frame->entry = vkd3d_malloc(size)))
                    return VKD3D_ERROR_OUT_OF_MEMORY;
                memcpy(frame->entry, a->values, size);
            }
            else
            {
                sm5_index_forget_written(a, ins_idx);
            }
            return VKD3D_OK;

        case VSIR_OP_ELSE:
            if (!frame || frame->opcode != VSIR_OP_IF || frame->first_exit)
                return VKD3D_ERROR_INVALID_SHADER;
            if (!(frame->first_exit = vkd3d_malloc(size)))
                return VKD3D_ERROR_OUT_OF_MEMORY;
            memcpy(frame->first_exit, a->values, size);
            memcpy(a->values, frame->entry, size);
            return VKD3D_OK;

        case VSIR_OP_ENDIF:
            if (!frame || frame->opcode != VSIR_OP_IF)
                return VKD3D_ERROR_INVALID_SHADER;
            sm5_index_join(a, frame->first_exit ? frame->first_exit : frame->entry);
            sm5_index_pop_frame(a);
            return VKD3D_OK;

        case VSIR_OP_CASE:
        case VSIR_OP_DEFAULT:
            if (!frame || frame->opcode != VSIR_OP_SWITCH)
                return VKD3D_ERROR_INVALID_SHADER;
            sm5_index_forget_written(a, frame->start);
            return VKD3D_OK;

        case VSIR_OP_ENDLOOP:
        case VSIR_OP_ENDSWITCH:
            if (!frame || frame->opcode != (ins->opcode == VSIR_OP_ENDLOOP ? VSIR_OP_LOOP : VSIR_OP_SWITCH))
                return VKD3D_ERROR_INVALID_SHADER;
            sm5_index_forget_written(a, frame->start);
            sm5_index_pop_frame(a);
            return VKD3D_OK;

        case VSIR_OP_HS_CONTROL_POINT_PHASE:
        case VSIR_OP_HS_FORK_PHASE:
        case VSIR_OP_HS_JOIN_PHASE:
            memset(a->values, 0, size);
            return VKD3D_OK;

        default:
            return VKD3D_OK;
    }
}

/* Outputs at a return of a structured program: those that every return agrees on keep their expressions. */
static void sm5_index_return(struct sm5_index_analysis *a)
{
    const unsigned int *values = &a->values[a->temp_count * VKD3D_VEC4_SIZE];
    size_t i;

    for (i = 0; i < ARRAY_SIZE(a->outputs); ++i)
    {
        if (!a->return_count)
            a->outputs[i].value = values[i];
        else if (a->outputs[i].value != values[i])
            a->outputs[i].value = 0;
    }
}

/* Temps are followed in structured programs without subroutines. */
static bool sm5_index_tracks_temps(struct vsir_program *program)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct vkd3d_shader_instruction *ins;

    if (program->cf_type != VSIR_CF_STRUCTURED)
        return false;
    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        if (ins->opcode == VSIR_OP_CALL || ins->opcode == VSIR_OP_CALLNZ || ins->opcode == VSIR_OP_FCALL
                || ins->opcode == VSIR_OP_LABEL)
            return false;
    }
    return true;
}

static bool sm5_index_distinct(const struct sm5_index_analysis *a, unsigned int v0, unsigned int v1)
{
    const struct vkd3d_shader_index_node *node;
    unsigned int values[2] = {v0, v1}, i;
    uint32_t addends[2] = {0};

    for (i = 0; i < 2; ++i)
    {
        node = sm5_index_get_node(a, values[i]);
        if (node->op == VKD3D_SHADER_INDEX_OP_LITERAL)
        {
            addends[i] = node->u.literal;
            values[i] = 0;
        }
        else if (node->op == VKD3D_SHADER_INDEX_OP_ADD && sm5_index_is_literal(a, node->u.operands[1] + 1))
        {
            addends[i] = sm5_index_get_node(a, node->u.operands[1] + 1)->u.literal;
            values[i] = node->u.operands[0] + 1;
        }
    }
    return values[0] == values[1] && addends[0] != addends[1];
}

/* Chooses the accesses that get slots. */
static enum vkd3d_result sm5_index_assign_slots(struct sm5_index_analysis *a)
{
    struct sm5_index_access *access;
    struct sm5_index_range *range;
    size_t i, j;

    /* Two expressions of one UAV array can have the same value. With a register for each descriptor both
     * accesses use the same one then; with slots they use two registers with one resource, whose order is
     * not defined in the target when one of them writes. */
    for (i = 0; i < a->access_count; ++i)
    {
        access = &a->accesses[i];
        range = &a->ranges[access->range];
        if (!range->written || range->may_alias)
            continue;
        if (range->elements)
            range->may_alias = true;
        for (j = 0; j < i && !range->may_alias; ++j)
        {
            if (a->accesses[j].range == access->range && a->accesses[j].value != access->value
                    && !sm5_index_distinct(a, a->accesses[j].value, access->value))
                range->may_alias = true;
        }
        if (range->may_alias && !(a->flags & VKD3D_SHADER_DESCRIPTOR_INDEX_ALIASING_UAVS))
            range->elements = range->elements_only = true;
    }

    for (i = 0; i < a->access_count; ++i)
    {
        access = &a->accesses[i];
        range = &a->ranges[access->range];
        if (!access->value || range->elements_only)
            continue;
        /* The register of the element. An unbounded range may get fewer registers than it has descriptors. */
        if (range->elements && range->range.last != ~0u && sm5_index_is_literal(a, access->value))
            continue;

        for (j = 0; j < a->slot_count; ++j)
        {
            if (a->slots[j].range == access->range && a->slots[j].value == access->value)
                break;
        }
        if (j == a->slot_count)
        {
            if (!vkd3d_array_reserve((void **)&a->slots, &a->slot_capacity, a->slot_count + 1, sizeof(*a->slots)))
                return VKD3D_ERROR_OUT_OF_MEMORY;
            a->slots[j].range = access->range;
            a->slots[j].value = access->value;
            ++a->slot_count;
        }
        access->slot = j + 1;
    }
    return VKD3D_OK;
}

static void sm5_index_analysis_cleanup(struct sm5_index_analysis *a)
{
    while (a->frame_count)
        sm5_index_pop_frame(a);
    vkd3d_free(a->frames);
    vkd3d_free(a->values);
    vkd3d_free(a->ssas);
    vkd3d_free(a->slots);
    vkd3d_free(a->accesses);
    vkd3d_free(a->ranges);
    vkd3d_free(a->nodes);
}

/* With "outputs" the outputs are wanted, if the caller asked for them. */
static enum vkd3d_result sm5_index_analysis_init(struct sm5_index_analysis *a, struct vsir_program *program,
        const struct vkd3d_shader_descriptor_index_info *info, bool outputs)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct vkd3d_shader_instruction *ins;
    unsigned int block = 0, i;
    bool analyse = false;
    enum vkd3d_result ret;

    memset(a, 0, sizeof(*a));
    a->program = program;
    a->info = info;
    a->flags = info->flags;
    if (!outputs || program->shader_version.type != VKD3D_SHADER_TYPE_VERTEX)
        a->flags &= ~VKD3D_SHADER_DESCRIPTOR_INDEX_OUTPUTS;

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        const struct vsir_register_range *range;
        struct sm5_index_range *r;
        struct vsir_operand *reg;

        if (!(range = sm5_remap_declaration(ins, &reg)))
            continue;
        if (!vkd3d_array_reserve((void **)&a->ranges, &a->range_capacity, a->range_count + 1, sizeof(*a->ranges)))
            goto out_of_memory;
        r = &a->ranges[a->range_count++];
        memset(r, 0, sizeof(*r));
        r->type = reg->type;
        r->id = reg->idx[0].offset;
        r->range = *range;
        if (range->first != range->last)
            analyse = true;
    }
    if (!analyse && !(a->flags & VKD3D_SHADER_DESCRIPTOR_INDEX_OUTPUTS))
        return VKD3D_OK;

    if (program->cf_type == VSIR_CF_BLOCKS && program->ssa_count
            && !(a->ssas = vkd3d_calloc(program->ssa_count, VKD3D_VEC4_SIZE * sizeof(*a->ssas))))
        goto out_of_memory;
    if (sm5_index_tracks_temps(program))
    {
        a->temp_count = program->temp_count;
        a->value_count = (size_t)a->temp_count * VKD3D_VEC4_SIZE + ARRAY_SIZE(a->outputs);
        if (!(a->values = vkd3d_calloc(a->value_count, sizeof(*a->values))))
            goto out_of_memory;
    }

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        if (vsir_instruction_is_dcl(ins))
            continue;
        if (ins->opcode == VSIR_OP_LABEL && program->cf_type == VSIR_CF_BLOCKS)
        {
            ++block;
            continue;
        }

        for (i = 0; i < ins->dst_count; ++i)
        {
            if (!sm5_index_add_accesses(a, ins, &ins->dst[i].reg, false))
                goto out_of_memory;
        }
        for (i = 0; i < ins->src_count; ++i)
        {
            if (!sm5_index_add_accesses(a, ins, &ins->src[i].reg, true))
                goto out_of_memory;
        }

        if (ins->opcode == VSIR_OP_RET || ins->opcode == VSIR_OP_RETP)
        {
            if (a->values)
                sm5_index_return(a);
            ++a->return_count;
            a->return_block = block;
        }
        if (a->values && (ret = sm5_index_control_flow(a, ins, it.idx)) < 0)
        {
            sm5_index_analysis_cleanup(a);
            return ret;
        }
        sm5_index_write(a, ins, block, true);
    }
    if (a->out_of_memory)
        goto out_of_memory;

    /* A program in blocks: an output has the expression of its only write if that is in the first block or in
     * the one that returns. */
    if (!a->values)
    {
        for (i = 0; i < ARRAY_SIZE(a->outputs); ++i)
        {
            if (program->cf_type != VSIR_CF_BLOCKS || a->return_count != 1 || a->outputs[i].write_count != 1
                    || (a->outputs[i].block != 1 && a->outputs[i].block != a->return_block))
                a->outputs[i].value = 0;
        }
    }

    if ((ret = sm5_index_assign_slots(a)) < 0)
        sm5_index_analysis_cleanup(a);
    return ret;

out_of_memory:
    sm5_index_analysis_cleanup(a);
    return VKD3D_ERROR_OUT_OF_MEMORY;
}

/* Marks a node and its operands in "used". */
static void sm5_index_mark_nodes(const struct sm5_index_analysis *a, unsigned int *used, unsigned int value)
{
    unsigned int count, i, j;

    used[value - 1] = 1;
    for (i = value; i--;)
    {
        if (!used[i])
            continue;
        count = vsir_index_op_operand_count(a->nodes[i].node.op);
        for (j = 0; j < count; ++j)
            used[a->nodes[i].node.u.operands[j]] = 1;
    }
}

static bool sm5_index_slot_has_window(const struct sm5_index_analysis *a, unsigned int slot)
{
    size_t i;

    if (sm5_index_is_literal(a, a->slots[slot].value))
        return false;
    for (i = 0; i < a->access_count; ++i)
    {
        if (a->accesses[i].slot == slot + 1 && !a->accesses[i].window)
            return false;
    }
    return true;
}

/* Fills the output members of struct vkd3d_shader_descriptor_index_info, which are zero, after a scan for
 * descriptors. */
enum vkd3d_result vsir_program_scan_descriptor_indices(struct vsir_program *program,
        struct vkd3d_shader_scan_descriptor_info *descriptors, struct vkd3d_shader_descriptor_index_info *info)
{
    const struct vsir_signature *signature = &program->output_signature;
    unsigned int *map = NULL, i, j, k, count;
    struct vkd3d_shader_index_output *output;
    struct sm5_index_analysis a;
    enum vkd3d_result ret;

    if ((ret = sm5_index_analysis_init(&a, program, info, true)) < 0)
        return ret;

    ret = VKD3D_ERROR_OUT_OF_MEMORY;
    if (!(map = vkd3d_calloc(a.node_count + 1, sizeof(*map))))
        goto done;
    if (a.slot_count && !(info->slots = vkd3d_calloc(a.slot_count, sizeof(*info->slots))))
        goto done;
    if (a.flags & VKD3D_SHADER_DESCRIPTOR_INDEX_OUTPUTS
            && !(info->outputs = vkd3d_calloc(ARRAY_SIZE(a.outputs), sizeof(*info->outputs))))
        goto done;

    for (i = 0; i < a.range_count; ++i)
    {
        const struct sm5_index_range *range = &a.ranges[i];

        if (range->range.first == range->range.last)
            continue;
        for (j = 0; j < program->descriptors.count; ++j)
        {
            if (program->descriptors.descriptors[j].type == sm5_remap_descriptor_type(range->type)
                    && program->descriptors.descriptors[j].register_id == range->id)
                break;
        }
        if (j == program->descriptors.count || j >= descriptors->descriptor_count)
        {
            ret = VKD3D_ERROR_INVALID_SHADER;
            goto done;
        }
        if (!range->elements)
            descriptors->descriptors[j].flags |= VKD3D_SHADER_DESCRIPTOR_INFO_FLAG_INDEX_SLOTS;
        for (k = 0; k < a.slot_count; ++k)
        {
            if (a.slots[k].range != i)
                continue;
            info->slots[k].descriptor = descriptors->descriptors[j];
            if (range->may_alias)
                info->slots[k].flags |= VKD3D_SHADER_DESCRIPTOR_INDEX_SLOT_FLAG_MAY_ALIAS;
        }
    }
    info->slot_count = a.slot_count;

    for (i = 0; i < a.slot_count; ++i)
    {
        if (sm5_index_slot_has_window(&a, i))
            info->slots[i].flags |= VKD3D_SHADER_DESCRIPTOR_INDEX_SLOT_FLAG_WINDOW;
        info->slots[i].window = 1;
        for (j = 0; j < i; ++j)
            info->slots[i].slot += info->slots[j].descriptor.type == info->slots[i].descriptor.type;
        info->slots[i].node = a.slots[i].value;
        sm5_index_mark_nodes(&a, map, a.slots[i].value);
    }

    if (info->outputs)
    {
        for (i = 0, count = 0; i < signature->element_count; ++i)
        {
            const struct vsir_signature_element *e = &signature->elements[i];

            for (j = 0; j < e->register_count; ++j, ++count)
            {
                for (k = 0; k < VKD3D_VEC4_SIZE; ++k)
                {
                    unsigned int reg = e->register_index + j, value;

                    if (e->sysval_semantic != VKD3D_SHADER_SV_NONE || reg >= MAX_REG_OUTPUT || !(e->mask & (1u << k))
                            || !(value = a.outputs[reg * VKD3D_VEC4_SIZE + k].value))
                        continue;
                    output = &info->outputs[info->output_count++];
                    output->io.element = count;
                    output->io.register_index = reg;
                    output->io.component = k;
                    output->node = value;
                    sm5_index_mark_nodes(&a, map, value);
                }
            }
        }
    }

    /* The nodes in use, in their order. */
    for (i = 0; i < a.node_count; ++i)
        info->node_count += map[i];
    if (info->node_count && !(info->nodes = vkd3d_calloc(info->node_count, sizeof(*info->nodes))))
        goto done;
    for (i = 0, count = 0; i < a.node_count; ++i)
    {
        if (!map[i])
            continue;
        info->nodes[count] = a.nodes[i].node;
        for (j = 0; j < vsir_index_op_operand_count(a.nodes[i].node.op); ++j)
            info->nodes[count].u.operands[j] = map[a.nodes[i].node.u.operands[j]];
        map[i] = count++;
    }
    for (i = 0; i < info->slot_count; ++i)
        info->slots[i].node = map[info->slots[i].node - 1];
    for (i = 0; i < info->output_count; ++i)
        info->outputs[i].node = map[info->outputs[i].node - 1];
    ret = VKD3D_OK;

done:
    if (ret < 0)
        vkd3d_shader_free_descriptor_index_info(info);
    vkd3d_free(map);
    sm5_index_analysis_cleanup(&a);
    return ret;
}

/* Moves the accesses with slots of struct vkd3d_shader_descriptor_index_info to ranges of their own, in
 * SM5_INDEX_SLOT_SPACE at the slot's register, and drops the arrays that no other access needs. An access to a slot
 * with a window keeps its index; sm5_lower_index_window() replaces it. */
enum vkd3d_result vsir_program_resolve_descriptor_indices(struct vsir_program *program,
        const struct vkd3d_shader_compile_info *compile_info, struct vkd3d_shader_message_context *message_context)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct vkd3d_shader_location location = {.source_name = compile_info->source_name};
    const struct vkd3d_shader_descriptor_index_info *info;
    unsigned int first_id = 0, i, j, count;
    struct vkd3d_shader_instruction *ins;
    const struct vsir_descriptor *array;
    struct vsir_register_range *range;
    struct vsir_descriptor *d;
    struct sm5_index_analysis a;
    struct vsir_operand *reg;
    enum vkd3d_result ret;

    if (!(info = vkd3d_find_struct(compile_info->next, DESCRIPTOR_INDEX_INFO)))
        return VKD3D_OK;
    if ((ret = sm5_index_analysis_init(&a, program, info, false)) < 0)
        return ret;

    for (i = 0; i < a.slot_count && i < info->slot_count; ++i)
    {
        if (info->slots[i].descriptor.type != sm5_remap_descriptor_type(a.ranges[a.slots[i].range].type)
                || info->slots[i].descriptor.register_space != a.ranges[a.slots[i].range].range.space
                || info->slots[i].descriptor.register_index != a.ranges[a.slots[i].range].range.first)
            break;
    }
    for (j = 0; i == a.slot_count && i == info->slot_count && j < a.slot_count; ++j)
    {
        const struct vkd3d_shader_descriptor_index_slot *slot = &info->slots[j];

        if (slot->window <= 1 || (slot->window <= SM5_INDEX_WINDOW_MAX && !(slot->key & 3)
                && sm5_index_slot_has_window(&a, j)))
            continue;
        vkd3d_shader_error(message_context, &location, VKD3D_SHADER_ERROR_TPF_INVALID_REGISTER_RANGE,
                "Slot %u of the descriptor index information can't have a window of %u registers with key %u.",
                j, slot->window, slot->key);
        ret = VKD3D_ERROR_INVALID_ARGUMENT;
        goto done;
    }
    if (i < a.slot_count || i < info->slot_count)
    {
        vkd3d_shader_error(message_context, &location, VKD3D_SHADER_ERROR_TPF_INVALID_REGISTER_RANGE,
                "The descriptor index information has %u slots that differ from the %zu of the shader.",
                info->slot_count, a.slot_count);
        ret = VKD3D_ERROR_INVALID_ARGUMENT;
        goto done;
    }

    /* The slots' ranges have the IDs after the declared ones. */
    for (i = 0; i < a.range_count; ++i)
        first_id = max(first_id, a.ranges[i].id + 1);

    ret = VKD3D_ERROR_OUT_OF_MEMORY;
    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        struct vkd3d_shader_instruction declaration;
        const struct sm5_index_range *r;

        if (!(range = sm5_remap_declaration(ins, &reg)) || range->first == range->last
                || !(r = sm5_index_find_range(&a, reg)))
            continue;
        declaration = *ins;
        for (i = 0, count = 0; i < a.slot_count; ++i)
            count += a.slots[i].range == r - a.ranges;
        if (!r->elements)
            vkd3d_shader_instruction_make_nop(ins);
        if (count && !vsir_program_iterator_insert_after(&it, count))
            goto done;
        for (i = 0; i < a.slot_count; ++i)
        {
            if (a.slots[i].range != r - a.ranges)
                continue;
            ins = vsir_program_iterator_next(&it);
            *ins = declaration;
            range = sm5_remap_declaration(ins, &reg);
            range->space = SM5_INDEX_SLOT_SPACE;
            range->first = info->slots[i].slot;
            range->last = range->first + max(info->slots[i].window, 1) - 1;
            reg->idx[0].offset = first_id + i;
            for (j = 1; j < reg->idx_count; ++j)
                reg->idx[j].offset = j == 1 ? range->first : range->last;

            if (!program->normalisation_flags.has_descriptor_info
                    || !(array = vkd3d_shader_find_descriptor(&program->descriptors,
                    sm5_remap_descriptor_type(r->type), r->id)))
                continue;
            j = array - program->descriptors.descriptors;
            if (!(d = vsir_program_add_descriptor(program, sm5_remap_descriptor_type(r->type), first_id + i, range,
                    array->resource_type, array->resource_data_type)))
                goto done;
            array = &program->descriptors.descriptors[j];
            d->flags = array->flags;
            d->sample_count = array->sample_count;
            d->buffer_size = array->buffer_size;
            d->structure_stride = array->structure_stride;
            d->uav_flags = array->uav_flags;
        }
    }

    for (i = 0; i < a.access_count; ++i)
    {
        if (!a.accesses[i].slot)
            continue;
        reg = a.accesses[i].reg;
        reg->idx[0].offset = first_id + a.accesses[i].slot - 1;
        reg->non_uniform = false;
        if (info->slots[a.accesses[i].slot - 1].window > 1)
            continue;
        reg->idx[1].offset = info->slots[a.accesses[i].slot - 1].slot;
        reg->idx[1].rel_addr = NULL;
    }
    ret = VKD3D_OK;

done:
    sm5_index_analysis_cleanup(&a);
    return ret;
}

/* WINESKIN: a DXIL (shader model 6.x) program written as 5.0 bytecode for a Direct3D 11 device.
 * vsir_program_lower_sm6_for_sm5() checks for features that 5.0 cannot express, lowers the SM6 opcodes
 * that have no 5.0 encoding to 5.0 instruction sequences, structurizes the control flow (if/loop, as the
 * bytecode writer encodes it), and puts the program into the shader model 4 form that tpf_compile()
 * writes: I/O registers by register index with dcl_input/dcl_output declarations made from the
 * signatures, one immediate constant buffer, and operand dimensions as the 4.x/5.0 encoding has them.
 * vsir_program_remap_descriptors_for_sm5() then moves the descriptors to flat registers. */

static enum vkd3d_result sm5_error(struct vsir_transformation_context *ctx,
        const struct vkd3d_shader_location *location, bool expressible, const char *feature)
{
    if (expressible)
        vkd3d_shader_error(ctx->message_context, location, VKD3D_SHADER_ERROR_TPF_NOT_IMPLEMENTED,
                "Translating DXIL to shader model 5.0: %s is not implemented.", feature);
    else
        vkd3d_shader_error(ctx->message_context, location, VKD3D_SHADER_ERROR_TPF_NOT_IMPLEMENTED,
                "Translating DXIL to shader model 5.0: %s cannot be expressed in shader model 5.0.", feature);
    return VKD3D_ERROR_NOT_IMPLEMENTED;
}

static const char *sm5_unsupported_opcode(enum vkd3d_shader_opcode opcode)
{
    switch (opcode)
    {
        case VSIR_OP_WAVE_ACTIVE_ALL_EQUAL:
        case VSIR_OP_WAVE_ACTIVE_BALLOT:
        case VSIR_OP_WAVE_ACTIVE_BIT_AND:
        case VSIR_OP_WAVE_ACTIVE_BIT_OR:
        case VSIR_OP_WAVE_ACTIVE_BIT_XOR:
        case VSIR_OP_WAVE_ALL_BIT_COUNT:
        case VSIR_OP_WAVE_ALL_TRUE:
        case VSIR_OP_WAVE_ANY_TRUE:
        case VSIR_OP_WAVE_IS_FIRST_LANE:
        case VSIR_OP_WAVE_OP_ADD:
        case VSIR_OP_WAVE_OP_IMAX:
        case VSIR_OP_WAVE_OP_IMIN:
        case VSIR_OP_WAVE_OP_MAX:
        case VSIR_OP_WAVE_OP_MIN:
        case VSIR_OP_WAVE_OP_MUL:
        case VSIR_OP_WAVE_OP_UMAX:
        case VSIR_OP_WAVE_OP_UMIN:
        case VSIR_OP_WAVE_PREFIX_BIT_COUNT:
        case VSIR_OP_WAVE_READ_LANE_AT:
        case VSIR_OP_WAVE_READ_LANE_FIRST:
            return "a wave operation";

        case VSIR_OP_QUAD_READ_ACROSS_D:
        case VSIR_OP_QUAD_READ_ACROSS_X:
        case VSIR_OP_QUAD_READ_ACROSS_Y:
        case VSIR_OP_QUAD_READ_LANE_AT:
            return "a quad operation";

        case VSIR_OP_DADD:
        case VSIR_OP_DDIV:
        case VSIR_OP_DFMA:
        case VSIR_OP_DMAX:
        case VSIR_OP_DMIN:
        case VSIR_OP_DMOV:
        case VSIR_OP_DMOVC:
        case VSIR_OP_DMUL:
        case VSIR_OP_DRCP:
        case VSIR_OP_DEQO:
        case VSIR_OP_DGEO:
        case VSIR_OP_DLT:
        case VSIR_OP_DNE:
        case VSIR_OP_DTOF:
        case VSIR_OP_DTOI:
        case VSIR_OP_DTOU:
        case VSIR_OP_FTOD:
        case VSIR_OP_ITOD:
        case VSIR_OP_UTOD:
            return "double precision arithmetic";

        default:
            return NULL;
    }
}

struct sm5_u64_switch
{
    const struct vkd3d_shader_instruction *ins;
    struct vsir_src_operand low;
    struct vsir_src_operand high;
    unsigned int selector_ssa;
    unsigned int vector_ssa;
};

static void sm5_count_ssa_use(const struct vsir_operand *reg, unsigned int *uses, unsigned int count)
{
    unsigned int i;

    for (i = 0; i < reg->idx_count; ++i)
        if (reg->idx[i].rel_addr)
            sm5_count_ssa_use(&reg->idx[i].rel_addr->reg, uses, count);
    if (reg->type == VSIR_REGISTER_SSA && reg->idx[0].offset < count)
        ++uses[reg->idx[0].offset];
}

static bool sm5_get_u64_switch(struct sm5_u64_switch *s, const struct vkd3d_shader_instruction *ins,
        const struct vkd3d_shader_instruction * const *defs, const unsigned int *uses, unsigned int ssa_count)
{
    const struct vkd3d_shader_instruction *selector_def, *vector_def;
    const struct vsir_src_operand *selector, *vector, *cb;
    unsigned int component, i, physical;

    if (ins->opcode != VSIR_OP_SWITCH_MONOLITHIC || !ins->src_count)
        return false;
    selector = &ins->src[0];
    if (selector->reg.type != VSIR_REGISTER_SSA || selector->reg.data_type != VSIR_DATA_U64
            || selector->reg.dimension != VSIR_DIMENSION_SCALAR
            || selector->reg.idx[0].offset >= ssa_count || uses[selector->reg.idx[0].offset] != 1)
        return false;
    selector_def = defs[selector->reg.idx[0].offset];
    if (!selector_def || selector_def->opcode != VSIR_OP_MOV
            || selector_def->dst_count != 1 || selector_def->src_count != 1)
        return false;
    vector = &selector_def->src[0];
    if (vector->reg.type != VSIR_REGISTER_SSA || vector->reg.data_type != VSIR_DATA_U64
            || vector->reg.idx[0].offset >= ssa_count || uses[vector->reg.idx[0].offset] != 1 || vector->modifiers)
        return false;
    vector_def = defs[vector->reg.idx[0].offset];
    if (!vector_def || vector_def->opcode != VSIR_OP_MOV
            || vector_def->dst_count != 1 || vector_def->src_count != 1)
        return false;
    cb = &vector_def->src[0];
    if (cb->reg.type != VSIR_REGISTER_CONSTBUFFER || cb->reg.data_type != VSIR_DATA_U64
            || cb->reg.dimension != VSIR_DIMENSION_VEC4 || cb->modifiers)
        return false;
    for (i = 3; i < ins->src_count; i += 2)
        if (ins->src[i].reg.type != VSIR_REGISTER_IMMCONST64
                || ins->src[i].reg.data_type != VSIR_DATA_U64)
            return false;

    component = vsir_swizzle_get_component(vector->swizzle, 0);
    component = vsir_swizzle_get_component(cb->swizzle, component);
    if (component >= 2)
        return false;
    physical = component * 2;
    s->ins = ins;
    s->low = *cb;
    s->low.reg.data_type = VSIR_DATA_U32;
    s->low.swizzle = vkd3d_shader_create_swizzle(physical, physical, physical, physical);
    s->high = *cb;
    s->high.reg.data_type = VSIR_DATA_U32;
    ++physical;
    s->high.swizzle = vkd3d_shader_create_swizzle(physical, physical, physical, physical);
    s->selector_ssa = selector->reg.idx[0].offset;
    s->vector_ssa = vector->reg.idx[0].offset;
    return true;
}

static struct vkd3d_shader_instruction *sm5_u64_switch_append(struct vsir_program *program,
        struct vkd3d_shader_instruction_array *instructions, const struct vkd3d_shader_location *location,
        enum vkd3d_shader_opcode opcode, unsigned int dst_count, unsigned int src_count)
{
    struct vkd3d_shader_instruction *ins;

    if (!(ins = shader_instruction_array_append(instructions)))
        return NULL;
    if (!vsir_instruction_init_with_params(program, ins, location, opcode, dst_count, src_count))
    {
        vkd3d_shader_instruction_make_nop(ins);
        return NULL;
    }
    return ins;
}

/* A DXIL switch can use a 64-bit selector even though shader model 5 cannot.
 * Lower the conservative MOV-from-constant-buffer shape to two 32-bit
 * comparisons before rejecting other 64-bit operations. */
static enum vkd3d_result sm5_lower_u64_switches(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    unsigned int block_count = program->block_count, ssa_count = program->ssa_count;
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    const struct vkd3d_shader_instruction **defs = NULL;
    struct vkd3d_shader_instruction_array instructions;
    struct sm5_u64_switch *switches = NULL, *s;
    bool *skip = NULL;
    unsigned int *uses = NULL;
    size_t switch_capacity = 0, switch_count = 0;
    struct vkd3d_shader_instruction *ins, *dst_ins;
    unsigned int i;

    (void)ctx;
    if (!program->ssa_count)
        return VKD3D_OK;
    if (!(defs = vkd3d_calloc(program->ssa_count, sizeof(*defs)))
            || !(uses = vkd3d_calloc(program->ssa_count, sizeof(*uses)))
            || !(skip = vkd3d_calloc(program->ssa_count, sizeof(*skip))))
        goto fail_alloc;

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        for (i = 0; i < ins->dst_count; ++i)
            if (ins->dst[i].reg.type == VSIR_REGISTER_SSA
                    && ins->dst[i].reg.idx[0].offset < program->ssa_count)
                defs[ins->dst[i].reg.idx[0].offset] = ins;
        for (i = 0; i < ins->src_count; ++i)
            sm5_count_ssa_use(&ins->src[i].reg, uses, program->ssa_count);
    }

    it = vsir_program_iterator(&program->instructions);
    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        struct sm5_u64_switch candidate;

        if (!sm5_get_u64_switch(&candidate, ins, defs, uses, program->ssa_count))
            continue;
        if (!vkd3d_array_reserve((void **)&switches, &switch_capacity,
                switch_count + 1, sizeof(*switches)))
            goto fail_alloc;
        switches[switch_count++] = candidate;
        skip[candidate.selector_ssa] = true;
        skip[candidate.vector_ssa] = true;
    }
    if (!switch_count)
        goto done;
    if (!shader_instruction_array_init(&instructions, program->instructions.count + switch_count * 8))
        goto fail_alloc;

    it = vsir_program_iterator(&program->instructions);
    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        unsigned int case_count, default_label, j;

        if (ins->dst_count == 1 && ins->dst[0].reg.type == VSIR_REGISTER_SSA
                && ins->dst[0].reg.idx[0].offset < program->ssa_count
                && skip[ins->dst[0].reg.idx[0].offset])
            continue;
        for (i = 0, s = NULL; i < switch_count; ++i)
            if (switches[i].ins == ins)
                s = &switches[i];
        if (!s)
        {
            if (!(dst_ins = shader_instruction_array_append(&instructions)))
                goto fail_instructions;
            *dst_ins = *ins;
            continue;
        }

        case_count = (ins->src_count - 3) / 2;
        default_label = label_from_src_operand(&ins->src[1]);
        if (!case_count)
        {
            if (!(dst_ins = sm5_u64_switch_append(program, &instructions,
                    &ins->location, VSIR_OP_BRANCH, 0, 1)))
                goto fail_instructions;
            vsir_src_operand_init_label(&dst_ins->src[0], default_label);
        }
        for (j = 0; j < case_count; ++j)
        {
            uint64_t value = ins->src[3 + 2 * j].reg.u.immconst_u64[0];
            unsigned int fallthrough_label, case_label = label_from_src_operand(&ins->src[4 + 2 * j]);

            if (!(dst_ins = sm5_u64_switch_append(program, &instructions,
                    &ins->location, VSIR_OP_IEQ, 1, 2)))
                goto fail_instructions;
            vsir_dst_operand_init_ssa_bool(&dst_ins->dst[0], ssa_count);
            /* Each comparison owns the relative addresses of its constant buffer operand. */
            dst_ins->src[0] = s->low;
            if (!vsir_operand_clone_indirect_indices(&dst_ins->src[0].reg, program))
                goto fail_instructions;
            vsir_src_operand_init_const_u32(&dst_ins->src[1], value);

            if (!(dst_ins = sm5_u64_switch_append(program, &instructions,
                    &ins->location, VSIR_OP_IEQ, 1, 2)))
                goto fail_instructions;
            vsir_dst_operand_init_ssa_bool(&dst_ins->dst[0], ssa_count + 1);
            dst_ins->src[0] = s->high;
            if (!vsir_operand_clone_indirect_indices(&dst_ins->src[0].reg, program))
                goto fail_instructions;
            vsir_src_operand_init_const_u32(&dst_ins->src[1], value >> 32);

            if (!(dst_ins = sm5_u64_switch_append(program, &instructions,
                    &ins->location, VSIR_OP_AND, 1, 2)))
                goto fail_instructions;
            vsir_dst_operand_init_ssa_bool(&dst_ins->dst[0], ssa_count + 2);
            vsir_src_operand_init_ssa_bool(&dst_ins->src[0], ssa_count);
            vsir_src_operand_init_ssa_bool(&dst_ins->src[1], ssa_count + 1);

            fallthrough_label = j == case_count - 1 ? default_label : block_count + 1;
            if (!(dst_ins = sm5_u64_switch_append(program, &instructions,
                    &ins->location, VSIR_OP_BRANCH, 0, 3)))
                goto fail_instructions;
            vsir_src_operand_init_ssa_bool(&dst_ins->src[0], ssa_count + 2);
            vsir_src_operand_init_label(&dst_ins->src[1], case_label);
            vsir_src_operand_init_label(&dst_ins->src[2], fallthrough_label);
            ssa_count += 3;

            if (j != case_count - 1)
            {
                if (!(dst_ins = sm5_u64_switch_append(program, &instructions,
                        &ins->location, VSIR_OP_LABEL, 0, 1)))
                    goto fail_instructions;
                vsir_src_operand_init_label(&dst_ins->src[0], ++block_count);
            }
        }
    }

    vsir_program_replace_instructions(program, &instructions);
    program->block_count = block_count;
    program->ssa_count = ssa_count;
    program->global_flags &= ~VKD3DSGF_ENABLE_INT64;
    goto done;

fail_instructions:
    shader_instruction_array_cleanup(&instructions);
fail_alloc:
    vkd3d_free(defs);
    vkd3d_free(uses);
    vkd3d_free(skip);
    vkd3d_free(switches);
    return VKD3D_ERROR_OUT_OF_MEMORY;

done:
    vkd3d_free(defs);
    vkd3d_free(uses);
    vkd3d_free(skip);
    vkd3d_free(switches);
    return VKD3D_OK;
}

static enum vkd3d_result sm5_check_operand(struct vsir_transformation_context *ctx,
        const struct vkd3d_shader_instruction *ins, const struct vsir_operand *reg)
{
    enum vkd3d_result ret;
    unsigned int i;

    for (i = 0; i < reg->idx_count; ++i)
    {
        if (reg->idx[i].rel_addr && (ret = sm5_check_operand(ctx, ins, &reg->idx[i].rel_addr->reg)) < 0)
            return ret;
    }

    if (data_type_is_64_bit(reg->data_type) || reg->type == VSIR_REGISTER_IMMCONST64)
        return sm5_error(ctx, &ins->location, false, "a 64-bit integer or double precision value");
    if (reg->data_type == VSIR_DATA_F16 || reg->data_type == VSIR_DATA_I16 || reg->data_type == VSIR_DATA_U16)
        return sm5_error(ctx, &ins->location, false, "a native 16-bit value");

    switch (reg->type)
    {
        case VSIR_REGISTER_WAVELANECOUNT:
        case VSIR_REGISTER_WAVELANEINDEX:
            return sm5_error(ctx, &ins->location, false, "a wave operation");

        case VSIR_REGISTER_GROUPSHAREDMEM:
            /* Loads and stores address raw TGSM with a separate byte offset operand. */
            if (reg->idx_count > 1 && (reg->idx[1].rel_addr || reg->idx[1].offset))
                return sm5_error(ctx, &ins->location, true, "an indexed raw groupshared memory operand");
            break;

        default:
            break;
    }

    /* Dynamic indexing of a descriptor array (index 1 of a descriptor operand) is lowered by
     * vsir_program_remap_descriptors_for_sm5(). */
    return VKD3D_OK;
}

static enum vkd3d_result sm5_check_features(struct vsir_program *program, struct vsir_transformation_context *ctx)
{
    static const struct
    {
        uint64_t flag;
        const char *feature;
    }
    flags[] =
    {
        {VKD3DSGF_ENABLE_DOUBLE_PRECISION_FLOAT_OPS, "double precision arithmetic"},
        {VKD3DSGF_ENABLE_11_1_DOUBLE_EXTENSIONS, "double precision arithmetic"},
        {VKD3DSGF_ENABLE_INNER_COVERAGE, "inner coverage"},
        {VKD3DSGF_ENABLE_RASTERIZER_ORDERED_VIEWS, "a rasterizer ordered view"},
        {VKD3DSGF_ENABLE_WAVE_INTRINSICS, "a wave operation"},
        {VKD3DSGF_ENABLE_INT64, "a 64-bit integer"},
        {VKD3DSGF_ENABLE_VIEWID, "SV_ViewID"},
        {VKD3DSGF_ENABLE_BARYCENTRICS, "barycentrics"},
        {VKD3DSGF_ENABLE_NATIVE_LOW_PRECISION, "a native 16-bit value"},
        {VKD3DSGF_ENABLE_SHADINGRATE, "variable rate shading"},
        {VKD3DSGF_ENABLE_RAYTRACING_TIER_1_1, "raytracing"},
        {VKD3DSGF_ENABLE_SAMPLER_FEEDBACK, "sampler feedback"},
        {VKD3DSGF_ENABLE_ATOMIC_INT64_ON_TYPED_RESOURCE, "a 64-bit atomic operation"},
        {VKD3DSGF_ENABLE_ATOMIC_INT64_ON_GROUP_SHARED, "a 64-bit atomic operation"},
        {VKD3DSGF_ENABLE_DERIVATIVES_IN_MESH_AND_AMPLIFICATION_SHADERS, "a mesh or amplification shader"},
        {VKD3DSGF_ENABLE_RESOURCE_DESCRIPTOR_HEAP_INDEXING, "descriptor heap indexing"},
        {VKD3DSGF_ENABLE_SAMPLER_DESCRIPTOR_HEAP_INDEXING, "descriptor heap indexing"},
        {VKD3DSGF_ENABLE_ATOMIC_INT64_ON_DESCRIPTOR_HEAP_RESOURCE, "a 64-bit atomic operation"},
    };
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct vkd3d_shader_instruction *ins;
    enum vkd3d_result ret;
    const char *feature;
    unsigned int i;

    switch (program->shader_version.type)
    {
        case VKD3D_SHADER_TYPE_VERTEX:
        case VKD3D_SHADER_TYPE_PIXEL:
        case VKD3D_SHADER_TYPE_COMPUTE:
        case VKD3D_SHADER_TYPE_HULL:
        case VKD3D_SHADER_TYPE_DOMAIN:
        case VKD3D_SHADER_TYPE_GEOMETRY:
            break;

        default:
            return sm5_error(ctx, &ctx->null_location, true, "a library shader");
    }

    for (i = 0; i < ARRAY_SIZE(flags); ++i)
    {
        if (program->global_flags & flags[i].flag)
            return sm5_error(ctx, &ctx->null_location, false, flags[i].feature);
    }

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        if ((feature = sm5_unsupported_opcode(ins->opcode)))
            return sm5_error(ctx, &ins->location, false, feature);

        if (ins->opcode == VSIR_OP_DCL_IMMEDIATE_CONSTANT_BUFFER && ins->declaration.icb
                && data_type_is_64_bit(ins->declaration.icb->data_type))
            return sm5_error(ctx, &ins->location, false, "a 64-bit integer or double precision value");
        if (ins->opcode == VSIR_OP_DCL_INDEXABLE_TEMP
                && data_type_is_64_bit(ins->declaration.indexable_temp.data_type))
            return sm5_error(ctx, &ins->location, false, "a 64-bit integer or double precision value");
        if (ins->opcode == VSIR_OP_DCL_INDEXABLE_TEMP && program->shader_version.type == VKD3D_SHADER_TYPE_HULL)
            return sm5_error(ctx, &ins->location, true, "an indexable temp in a hull shader");

        for (i = 0; i < ins->dst_count; ++i)
        {
            if ((ret = sm5_check_operand(ctx, ins, &ins->dst[i].reg)) < 0)
                return ret;
        }
        for (i = 0; i < ins->src_count; ++i)
        {
            if ((ret = sm5_check_operand(ctx, ins, &ins->src[i].reg)) < 0)
                return ret;
        }
    }

    return VKD3D_OK;
}

/* Instruction lowering. New instructions go before the one being lowered, which becomes the last
 * instruction of its sequence and keeps its destination. */
struct sm5_lowering
{
    struct vsir_program *program;
    struct vsir_program_iterator *it;
    struct vkd3d_shader_location location;
};

static struct vkd3d_shader_instruction *sm5_emit(struct sm5_lowering *l, enum vkd3d_shader_opcode opcode,
        unsigned int dst_count, unsigned int src_count)
{
    struct vsir_program_iterator new_it;
    struct vkd3d_shader_instruction *ins;

    if (!(ins = vsir_program_iterator_insert_before(l->it, &new_it, 1)))
        return NULL;
    if (!vsir_instruction_init_with_params(l->program, ins, &l->location, opcode, dst_count, src_count))
    {
        vkd3d_shader_instruction_make_nop(ins);
        return NULL;
    }
    return ins;
}

/* An instruction "result = opcode(srcs)" with a new scalar SSA result. */
static bool sm5_emit_op(struct sm5_lowering *l, enum vkd3d_shader_opcode opcode, enum vsir_data_type data_type,
        struct vsir_src_operand *result, unsigned int src_count, const struct vsir_src_operand *srcs)
{
    struct vkd3d_shader_instruction *ins;
    unsigned int i, id;

    if (!(ins = sm5_emit(l, opcode, 1, src_count)))
        return false;
    for (i = 0; i < src_count; ++i)
    {
        ins->src[i] = srcs[i];
        if (!vsir_operand_clone_indirect_indices(&ins->src[i].reg, l->program))
            return false;
    }
    id = l->program->ssa_count++;
    vsir_dst_operand_init_ssa_scalar(&ins->dst[0], id, data_type);
    vsir_src_operand_init_ssa_scalar(result, id, data_type);
    return true;
}

static bool sm5_emit_op1(struct sm5_lowering *l, enum vkd3d_shader_opcode opcode, enum vsir_data_type data_type,
        struct vsir_src_operand *result, struct vsir_src_operand a)
{
    return sm5_emit_op(l, opcode, data_type, result, 1, &a);
}

static bool sm5_emit_op2(struct sm5_lowering *l, enum vkd3d_shader_opcode opcode, enum vsir_data_type data_type,
        struct vsir_src_operand *result, struct vsir_src_operand a, struct vsir_src_operand b)
{
    struct vsir_src_operand srcs[2] = {a, b};

    return sm5_emit_op(l, opcode, data_type, result, 2, srcs);
}

static bool sm5_emit_op3(struct sm5_lowering *l, enum vkd3d_shader_opcode opcode, enum vsir_data_type data_type,
        struct vsir_src_operand *result, struct vsir_src_operand a, struct vsir_src_operand b,
        struct vsir_src_operand c)
{
    struct vsir_src_operand srcs[3] = {a, b, c};

    return sm5_emit_op(l, opcode, data_type, result, 3, srcs);
}

static struct vsir_src_operand sm5_u32(uint32_t value)
{
    struct vsir_src_operand src;

    vsir_src_operand_init_const_u32(&src, value);
    return src;
}

static struct vsir_src_operand sm5_f32(float value)
{
    struct vsir_src_operand src;

    vsir_src_operand_init_const_f32(&src, value);
    return src;
}

static struct vsir_src_operand sm5_i32(int32_t value)
{
    struct vsir_src_operand src;

    vsir_src_operand_init_const_i32(&src, value);
    return src;
}

/* |a| of a signed integer. A constant's is computed here: the negated constant would be a constant float
 * register value with a NaN's bits, which a GLSL compiler may fold into another NaN (WineD3D keeps
 * integers in float registers). */
static bool sm5_emit_iabs(struct sm5_lowering *l, struct vsir_src_operand *result, struct vsir_src_operand a)
{
    unsigned int i;

    if (a.reg.type == VSIR_REGISTER_IMMCONST && a.modifiers == VKD3DSPSM_NONE)
    {
        *result = a;
        for (i = 0; i < VKD3D_VEC4_SIZE; ++i)
        {
            if ((int32_t)result->reg.u.immconst_u32[i] < 0)
                result->reg.u.immconst_u32[i] = -result->reg.u.immconst_u32[i];
        }
        return true;
    }
    return sm5_emit_op1(l, VSIR_OP_INEG, VSIR_DATA_I32, result, a)
            && sm5_emit_op2(l, VSIR_OP_IMAX, VSIR_DATA_I32, result, a, *result);
}

static struct vsir_src_operand sm5_f32_bits(uint32_t bits)
{
    struct vsir_src_operand src;

    vsir_src_operand_init_const_u32(&src, bits);
    src.reg.data_type = VSIR_DATA_F32;
    return src;
}

/* The operand read as another 32-bit type. */
static struct vsir_src_operand sm5_typed(struct vsir_src_operand src, enum vsir_data_type data_type)
{
    src.reg.data_type = data_type;
    return src;
}

static struct vsir_src_operand sm5_modified(struct vsir_src_operand src, enum vkd3d_shader_src_modifier modifier)
{
    src.modifiers = modifier;
    return src;
}

/* The instruction being lowered becomes "dst = opcode(srcs)". */
static bool sm5_finish(struct sm5_lowering *l, enum vkd3d_shader_opcode opcode,
        unsigned int src_count, const struct vsir_src_operand *srcs)
{
    struct vkd3d_shader_instruction *ins = vsir_program_iterator_current(l->it);
    struct vsir_src_operand *new_srcs;
    unsigned int i;

    if (!(new_srcs = vsir_program_get_src_operands(l->program, src_count)))
        return false;
    for (i = 0; i < src_count; ++i)
    {
        new_srcs[i] = srcs[i];
        if (!vsir_operand_clone_indirect_indices(&new_srcs[i].reg, l->program))
            return false;
    }
    ins->opcode = opcode;
    ins->src = new_srcs;
    ins->src_count = src_count;
    ins->flags = 0;
    return true;
}

static bool sm5_finish1(struct sm5_lowering *l, enum vkd3d_shader_opcode opcode, struct vsir_src_operand a)
{
    return sm5_finish(l, opcode, 1, &a);
}

static bool sm5_finish2(struct sm5_lowering *l, enum vkd3d_shader_opcode opcode,
        struct vsir_src_operand a, struct vsir_src_operand b)
{
    struct vsir_src_operand srcs[2] = {a, b};

    return sm5_finish(l, opcode, 2, srcs);
}

static bool sm5_finish3(struct sm5_lowering *l, enum vkd3d_shader_opcode opcode,
        struct vsir_src_operand a, struct vsir_src_operand b, struct vsir_src_operand c)
{
    struct vsir_src_operand srcs[3] = {a, b, c};

    return sm5_finish(l, opcode, 3, srcs);
}

/* An instruction with two destinations (imul, udiv, sincos), the result in destination "index" and
 * the null register in the other. */
static bool sm5_set_two_dsts(struct vsir_program *program, struct vkd3d_shader_instruction *ins,
        enum vkd3d_shader_opcode opcode, unsigned int index)
{
    struct vsir_dst_operand *dsts;

    if (!(dsts = vsir_program_get_dst_operands(program, 2)))
        return false;
    vsir_dst_operand_init_null(&dsts[!index]);
    dsts[index] = ins->dst[0];
    ins->dst = dsts;
    ins->dst_count = 2;
    ins->opcode = opcode;
    ins->flags = 0;
    return true;
}

/* sin and cos of "x" into new SSA values; either result may be NULL. */
static bool sm5_emit_sincos(struct sm5_lowering *l, struct vsir_src_operand x,
        struct vsir_src_operand *sin_result, struct vsir_src_operand *cos_result)
{
    struct vkd3d_shader_instruction *ins;
    unsigned int id;

    if (!(ins = sm5_emit(l, VSIR_OP_SINCOS, 2, 1)))
        return false;
    ins->src[0] = x;
    if (!vsir_operand_clone_indirect_indices(&ins->src[0].reg, l->program))
        return false;
    vsir_dst_operand_init_null(&ins->dst[0]);
    vsir_dst_operand_init_null(&ins->dst[1]);
    if (sin_result)
    {
        id = l->program->ssa_count++;
        vsir_dst_operand_init_ssa_scalar(&ins->dst[0], id, VSIR_DATA_F32);
        vsir_src_operand_init_ssa_scalar(sin_result, id, VSIR_DATA_F32);
    }
    if (cos_result)
    {
        id = l->program->ssa_count++;
        vsir_dst_operand_init_ssa_scalar(&ins->dst[1], id, VSIR_DATA_F32);
        vsir_src_operand_init_ssa_scalar(cos_result, id, VSIR_DATA_F32);
    }
    return true;
}

/* Unsigned quotient or remainder ("remainder") of "a" and "b" into a new SSA value. */
static bool sm5_emit_udiv(struct sm5_lowering *l, struct vsir_src_operand a, struct vsir_src_operand b,
        bool remainder, struct vsir_src_operand *result)
{
    struct vkd3d_shader_instruction *ins;
    unsigned int id;

    if (!(ins = sm5_emit(l, VSIR_OP_UDIV, 2, 2)))
        return false;
    ins->src[0] = a;
    ins->src[1] = b;
    vsir_dst_operand_init_null(&ins->dst[!remainder]);
    id = l->program->ssa_count++;
    vsir_dst_operand_init_ssa_scalar(&ins->dst[remainder], id, VSIR_DATA_U32);
    vsir_src_operand_init_ssa_scalar(result, id, VSIR_DATA_U32);
    return true;
}

/* acos(x) by the Abramowitz and Stegun 4.4.45 polynomial (error below 7e-5). */
static bool sm5_emit_acos(struct sm5_lowering *l, struct vsir_src_operand x, struct vsir_src_operand *result)
{
    struct vsir_src_operand ax, p, s, r, n, neg;

    return sm5_emit_op1(l, VSIR_OP_MOV, VSIR_DATA_F32, &ax, sm5_modified(x, VKD3DSPSM_ABS))
            && sm5_emit_op3(l, VSIR_OP_MAD, VSIR_DATA_F32, &p, ax, sm5_f32(-0.0187293f), sm5_f32(0.0742610f))
            && sm5_emit_op3(l, VSIR_OP_MAD, VSIR_DATA_F32, &p, p, ax, sm5_f32(-0.2121144f))
            && sm5_emit_op3(l, VSIR_OP_MAD, VSIR_DATA_F32, &p, p, ax, sm5_f32(1.5707288f))
            && sm5_emit_op2(l, VSIR_OP_ADD, VSIR_DATA_F32, &s, sm5_f32(1.0f), sm5_modified(ax, VKD3DSPSM_NEG))
            && sm5_emit_op1(l, VSIR_OP_SQRT, VSIR_DATA_F32, &s, s)
            && sm5_emit_op2(l, VSIR_OP_MUL, VSIR_DATA_F32, &r, p, s)
            && sm5_emit_op2(l, VSIR_OP_ADD, VSIR_DATA_F32, &n, sm5_f32(3.14159265f), sm5_modified(r, VKD3DSPSM_NEG))
            && sm5_emit_op2(l, VSIR_OP_LTO, VSIR_DATA_BOOL, &neg, x, sm5_f32(0.0f))
            && sm5_emit_op3(l, VSIR_OP_MOVC, VSIR_DATA_F32, result, neg, n, r);
}

/* atan(x) by a minimax polynomial on [0, 1] (error below 1e-5), with atan(x) = pi/2 - atan(1/x) above 1. */
static bool sm5_emit_atan(struct sm5_lowering *l, struct vsir_src_operand x, struct vsir_src_operand *result)
{
    struct vsir_src_operand ax, hi, lo, t, t2, p, r, c, big, neg;

    return sm5_emit_op1(l, VSIR_OP_MOV, VSIR_DATA_F32, &ax, sm5_modified(x, VKD3DSPSM_ABS))
            && sm5_emit_op2(l, VSIR_OP_MAX, VSIR_DATA_F32, &hi, ax, sm5_f32(1.0f))
            && sm5_emit_op2(l, VSIR_OP_MIN, VSIR_DATA_F32, &lo, ax, sm5_f32(1.0f))
            && sm5_emit_op2(l, VSIR_OP_DIV, VSIR_DATA_F32, &t, lo, hi)
            && sm5_emit_op2(l, VSIR_OP_MUL, VSIR_DATA_F32, &t2, t, t)
            && sm5_emit_op3(l, VSIR_OP_MAD, VSIR_DATA_F32, &p, t2, sm5_f32(-0.013480470f), sm5_f32(0.057477314f))
            && sm5_emit_op3(l, VSIR_OP_MAD, VSIR_DATA_F32, &p, p, t2, sm5_f32(-0.121239071f))
            && sm5_emit_op3(l, VSIR_OP_MAD, VSIR_DATA_F32, &p, p, t2, sm5_f32(0.195635925f))
            && sm5_emit_op3(l, VSIR_OP_MAD, VSIR_DATA_F32, &p, p, t2, sm5_f32(-0.332994597f))
            && sm5_emit_op3(l, VSIR_OP_MAD, VSIR_DATA_F32, &p, p, t2, sm5_f32(0.999995630f))
            && sm5_emit_op2(l, VSIR_OP_MUL, VSIR_DATA_F32, &r, p, t)
            && sm5_emit_op2(l, VSIR_OP_ADD, VSIR_DATA_F32, &c, sm5_f32(1.570796327f), sm5_modified(r, VKD3DSPSM_NEG))
            && sm5_emit_op2(l, VSIR_OP_LTO, VSIR_DATA_BOOL, &big, sm5_f32(1.0f), ax)
            && sm5_emit_op3(l, VSIR_OP_MOVC, VSIR_DATA_F32, &r, big, c, r)
            && sm5_emit_op2(l, VSIR_OP_LTO, VSIR_DATA_BOOL, &neg, x, sm5_f32(0.0f))
            && sm5_emit_op3(l, VSIR_OP_MOVC, VSIR_DATA_F32, result, neg, sm5_modified(r, VKD3DSPSM_NEG), r);
}

/* e^(scale * x) into a new SSA value. */
static bool sm5_emit_exp(struct sm5_lowering *l, struct vsir_src_operand x, float scale,
        struct vsir_src_operand *result)
{
    struct vsir_src_operand t;

    return sm5_emit_op2(l, VSIR_OP_MUL, VSIR_DATA_F32, &t, x, sm5_f32(scale * 1.44269504f))
            && sm5_emit_op1(l, VSIR_OP_EXP, VSIR_DATA_F32, result, t);
}

static enum vkd3d_result sm5_lower_instruction(struct sm5_lowering *l, struct vsir_transformation_context *ctx)
{
    struct vkd3d_shader_instruction *ins = vsir_program_iterator_current(l->it);
    enum vkd3d_shader_opcode opcode = ins->opcode;
    struct vsir_src_operand a, b, t, u, v, w, s, c;
    enum vsir_data_type src_type, dst_type;
    struct vsir_program *program = l->program;
    bool ok = true;

    l->location = ins->location;

    if (vsir_instruction_is_dcl(ins) || ins->opcode == VSIR_OP_LABEL || ins->opcode == VSIR_OP_BRANCH
            || ins->opcode == VSIR_OP_SWITCH_MONOLITHIC || ins->opcode == VSIR_OP_PHI)
        return VKD3D_OK;

    /* Flags that the 5.0 encoding gives no meaning. */
    switch (ins->opcode)
    {
        case VSIR_OP_RESINFO:
        case VSIR_OP_SAMPLE_INFO:
        case VSIR_OP_SYNC:
        case VSIR_OP_DISCARD:
        case VSIR_OP_IF:
        case VSIR_OP_BREAKP:
        case VSIR_OP_CONTINUEP:
        case VSIR_OP_RETP:
            break;

        default:
            ins->flags &= VKD3DSI_PRECISE_XYZW;
            break;
    }

    if (ins->src_count)
        a = ins->src[0];
    if (ins->src_count > 1)
        b = ins->src[1];
    if (ins->dst_count == 1 && ins->dst[0].reg.type != VSIR_REGISTER_NULL
            && ins->dst[0].write_mask && vsir_write_mask_component_count(ins->dst[0].write_mask) > 1)
    {
        switch (ins->opcode)
        {
            case VSIR_OP_IDIV:
            case VSIR_OP_IREM:
            case VSIR_OP_FREM:
            case VSIR_OP_ISNAN:
            case VSIR_OP_ISINF:
            case VSIR_OP_ISFINITE:
            case VSIR_OP_ORD:
            case VSIR_OP_UNO:
            case VSIR_OP_EQU:
            case VSIR_OP_NEO:
            case VSIR_OP_LTU:
            case VSIR_OP_GEU:
            case VSIR_OP_TAN:
            case VSIR_OP_ASIN:
            case VSIR_OP_ACOS:
            case VSIR_OP_ATAN:
            case VSIR_OP_HSIN:
            case VSIR_OP_HCOS:
            case VSIR_OP_HTAN:
                return sm5_error(ctx, &ins->location, true, "a vector operand of this instruction");
            default:
                break;
        }
    }

    switch (ins->opcode)
    {
        case VSIR_OP_ABS:
            ins->opcode = VSIR_OP_MOV;
            ins->src[0].modifiers = ins->src[0].modifiers == VKD3DSPSM_NEG ? VKD3DSPSM_ABSNEG : VKD3DSPSM_ABS;
            break;

        case VSIR_OP_NEG:
            if (data_type_is_integer(ins->src[0].reg.data_type))
            {
                ins->opcode = VSIR_OP_INEG;
                break;
            }
            ins->opcode = VSIR_OP_MOV;
            ins->src[0].modifiers = ins->src[0].modifiers == VKD3DSPSM_ABS ? VKD3DSPSM_ABSNEG : VKD3DSPSM_NEG;
            break;

        case VSIR_OP_SATURATE:
            ins->opcode = VSIR_OP_MOV;
            ins->dst[0].modifiers |= VKD3DSPDM_SATURATE;
            break;

        /* deriv_rtx/rty may be coarse or fine; they are the derivatives every 5.0 implementation has. */
        case VSIR_OP_DSX_COARSE:
            ins->opcode = VSIR_OP_DSX;
            break;

        case VSIR_OP_DSY_COARSE:
            ins->opcode = VSIR_OP_DSY;
            break;

        case VSIR_OP_IMUL_LOW:
            ok = sm5_set_two_dsts(program, ins, VSIR_OP_IMUL, 1);
            break;

        case VSIR_OP_UDIV_SIMPLE:
            ok = sm5_set_two_dsts(program, ins, VSIR_OP_UDIV, 0);
            break;

        case VSIR_OP_UREM:
            ok = sm5_set_two_dsts(program, ins, VSIR_OP_UDIV, 1);
            break;

        case VSIR_OP_SIN:
            ok = sm5_set_two_dsts(program, ins, VSIR_OP_SINCOS, 0);
            break;

        case VSIR_OP_COS:
            ok = sm5_set_two_dsts(program, ins, VSIR_OP_SINCOS, 1);
            break;

        case VSIR_OP_TAN:
            ok = sm5_emit_sincos(l, a, &s, &c) && sm5_finish2(l, VSIR_OP_DIV, s, c);
            break;

        case VSIR_OP_IDIV:
        case VSIR_OP_IREM:
            /* |a| / |b| unsigned, negated when the signs differ (the quotient) or when a is negative
             * (the remainder). */
            a = sm5_typed(a, VSIR_DATA_I32);
            b = sm5_typed(b, VSIR_DATA_I32);
            ok = sm5_emit_iabs(l, &t, a)
                    && sm5_emit_iabs(l, &u, b)
                    && sm5_emit_udiv(l, sm5_typed(t, VSIR_DATA_U32), sm5_typed(u, VSIR_DATA_U32),
                            opcode == VSIR_OP_IREM, &v)
                    && sm5_emit_op1(l, VSIR_OP_INEG, VSIR_DATA_I32, &w, sm5_typed(v, VSIR_DATA_I32));
            if (!ok)
                break;
            if (opcode == VSIR_OP_IDIV)
                ok = sm5_emit_op2(l, VSIR_OP_XOR, VSIR_DATA_I32, &s, a, b)
                        && sm5_emit_op2(l, VSIR_OP_ILT, VSIR_DATA_BOOL, &s, s, sm5_i32(0));
            else
                ok = sm5_emit_op2(l, VSIR_OP_ILT, VSIR_DATA_BOOL, &s, a, sm5_i32(0));
            ok = ok && sm5_finish3(l, VSIR_OP_MOVC, s, w, sm5_typed(v, VSIR_DATA_I32));
            break;

        case VSIR_OP_FREM:
            /* a - b * trunc(a / b) */
            ok = sm5_emit_op2(l, VSIR_OP_DIV, VSIR_DATA_F32, &t, a, b)
                    && sm5_emit_op1(l, VSIR_OP_ROUND_Z, VSIR_DATA_F32, &t, t)
                    && sm5_finish3(l, VSIR_OP_MAD, sm5_modified(t, VKD3DSPSM_NEG), b, a);
            break;

        case VSIR_OP_ISNAN:
            ok = sm5_finish2(l, VSIR_OP_NEU, a, a);
            break;

        case VSIR_OP_ISINF:
            ok = sm5_finish2(l, VSIR_OP_EQO, sm5_modified(a, VKD3DSPSM_ABS), sm5_f32_bits(0x7f800000));
            break;

        case VSIR_OP_ISFINITE:
            ok = sm5_finish2(l, VSIR_OP_LTO, sm5_modified(a, VKD3DSPSM_ABS), sm5_f32_bits(0x7f800000));
            break;

        case VSIR_OP_ORD:
            ok = sm5_emit_op2(l, VSIR_OP_EQO, VSIR_DATA_BOOL, &t, a, a)
                    && sm5_emit_op2(l, VSIR_OP_EQO, VSIR_DATA_BOOL, &u, b, b)
                    && sm5_finish2(l, VSIR_OP_AND, t, u);
            break;

        case VSIR_OP_UNO:
            ok = sm5_emit_op2(l, VSIR_OP_NEU, VSIR_DATA_BOOL, &t, a, a)
                    && sm5_emit_op2(l, VSIR_OP_NEU, VSIR_DATA_BOOL, &u, b, b)
                    && sm5_finish2(l, VSIR_OP_OR, t, u);
            break;

        case VSIR_OP_EQU:
            ok = sm5_emit_op2(l, VSIR_OP_EQO, VSIR_DATA_BOOL, &t, a, b)
                    && sm5_emit_op2(l, VSIR_OP_NEU, VSIR_DATA_BOOL, &u, a, a)
                    && sm5_emit_op2(l, VSIR_OP_NEU, VSIR_DATA_BOOL, &v, b, b)
                    && sm5_emit_op2(l, VSIR_OP_OR, VSIR_DATA_BOOL, &u, u, v)
                    && sm5_finish2(l, VSIR_OP_OR, t, u);
            break;

        case VSIR_OP_NEO:
            ok = sm5_emit_op2(l, VSIR_OP_NEU, VSIR_DATA_BOOL, &t, a, b)
                    && sm5_emit_op2(l, VSIR_OP_EQO, VSIR_DATA_BOOL, &u, a, a)
                    && sm5_emit_op2(l, VSIR_OP_EQO, VSIR_DATA_BOOL, &v, b, b)
                    && sm5_emit_op2(l, VSIR_OP_AND, VSIR_DATA_BOOL, &u, u, v)
                    && sm5_finish2(l, VSIR_OP_AND, t, u);
            break;

        case VSIR_OP_LTU:
            ok = sm5_emit_op2(l, VSIR_OP_GEO, VSIR_DATA_BOOL, &t, a, b) && sm5_finish1(l, VSIR_OP_NOT, t);
            break;

        case VSIR_OP_GEU:
            ok = sm5_emit_op2(l, VSIR_OP_LTO, VSIR_DATA_BOOL, &t, a, b) && sm5_finish1(l, VSIR_OP_NOT, t);
            break;

        case VSIR_OP_ITOI:
        case VSIR_OP_UTOU:
            src_type = ins->src[0].reg.data_type;
            dst_type = ins->dst[0].reg.data_type;
            /* Booleans are 0 or ~0u; 16-bit values (minimum precision) are 32-bit. */
            if (dst_type == VSIR_DATA_BOOL && src_type != VSIR_DATA_BOOL)
                ok = sm5_emit_op2(l, VSIR_OP_AND, VSIR_DATA_U32, &t, sm5_typed(a, VSIR_DATA_U32), sm5_u32(1))
                        && sm5_finish2(l, VSIR_OP_INE, t, sm5_u32(0));
            else if (src_type == VSIR_DATA_BOOL && dst_type != VSIR_DATA_BOOL && ins->opcode == VSIR_OP_UTOU)
                ok = sm5_finish2(l, VSIR_OP_AND, sm5_typed(a, dst_type), sm5_typed(sm5_u32(1), dst_type));
            else
                ins->opcode = VSIR_OP_MOV;
            break;

        case VSIR_OP_UTOF:
        case VSIR_OP_ITOF:
            if (ins->src[0].reg.data_type == VSIR_DATA_BOOL)
                ok = sm5_finish3(l, VSIR_OP_MOVC, a,
                        sm5_f32(ins->opcode == VSIR_OP_ITOF ? -1.0f : 1.0f), sm5_f32(0.0f));
            break;

        case VSIR_OP_ACOS:
            ok = sm5_emit_acos(l, a, &t) && sm5_finish1(l, VSIR_OP_MOV, t);
            break;

        case VSIR_OP_ASIN:
            ok = sm5_emit_acos(l, a, &t)
                    && sm5_finish2(l, VSIR_OP_ADD, sm5_f32(1.57079633f), sm5_modified(t, VKD3DSPSM_NEG));
            break;

        case VSIR_OP_ATAN:
            ok = sm5_emit_atan(l, a, &t) && sm5_finish1(l, VSIR_OP_MOV, t);
            break;

        case VSIR_OP_HSIN:
            ok = sm5_emit_exp(l, a, 1.0f, &t) && sm5_emit_exp(l, a, -1.0f, &u)
                    && sm5_emit_op2(l, VSIR_OP_ADD, VSIR_DATA_F32, &t, t, sm5_modified(u, VKD3DSPSM_NEG))
                    && sm5_finish2(l, VSIR_OP_MUL, t, sm5_f32(0.5f));
            break;

        case VSIR_OP_HCOS:
            ok = sm5_emit_exp(l, a, 1.0f, &t) && sm5_emit_exp(l, a, -1.0f, &u)
                    && sm5_emit_op2(l, VSIR_OP_ADD, VSIR_DATA_F32, &t, t, u)
                    && sm5_finish2(l, VSIR_OP_MUL, t, sm5_f32(0.5f));
            break;

        case VSIR_OP_HTAN:
            /* (e^2x - 1) / (e^2x + 1), with x clamped to +-10 where tanh(x) is +-1 in single precision. */
            ok = sm5_emit_op2(l, VSIR_OP_MAX, VSIR_DATA_F32, &t, a, sm5_f32(-10.0f))
                    && sm5_emit_op2(l, VSIR_OP_MIN, VSIR_DATA_F32, &t, t, sm5_f32(10.0f))
                    && sm5_emit_exp(l, t, 2.0f, &u)
                    && sm5_emit_op2(l, VSIR_OP_ADD, VSIR_DATA_F32, &v, u, sm5_f32(-1.0f))
                    && sm5_emit_op2(l, VSIR_OP_ADD, VSIR_DATA_F32, &w, u, sm5_f32(1.0f))
                    && sm5_finish2(l, VSIR_OP_DIV, v, w);
            break;

        case VSIR_OP_MSAD:
        {
            /* WineD3D has no msad: for each byte k, accum += ref_k ? |ref_k - src_k| : 0. */
            struct vsir_src_operand acc = ins->src[2], r, d, n;
            unsigned int k;

            for (k = 0; k < 4 && ok; ++k)
            {
                ok = sm5_emit_op3(l, VSIR_OP_UBFE, VSIR_DATA_U32, &r, sm5_u32(8), sm5_u32(8 * k), a)
                        && sm5_emit_op3(l, VSIR_OP_UBFE, VSIR_DATA_U32, &s, sm5_u32(8), sm5_u32(8 * k), b)
                        && sm5_emit_op2(l, VSIR_OP_UMAX, VSIR_DATA_U32, &t, r, s)
                        && sm5_emit_op2(l, VSIR_OP_UMIN, VSIR_DATA_U32, &u, r, s)
                        && sm5_emit_op1(l, VSIR_OP_INEG, VSIR_DATA_U32, &u, u)
                        && sm5_emit_op2(l, VSIR_OP_IADD, VSIR_DATA_U32, &d, t, u)
                        && sm5_emit_op2(l, VSIR_OP_INE, VSIR_DATA_BOOL, &n, r, sm5_u32(0))
                        && sm5_emit_op2(l, VSIR_OP_AND, VSIR_DATA_U32, &d, d, n);
                if (ok && k < 3)
                    ok = sm5_emit_op2(l, VSIR_OP_IADD, VSIR_DATA_U32, &acc, acc, d);
            }
            ok = ok && sm5_finish2(l, VSIR_OP_IADD, acc, d);
            break;
        }

        default:
            break;
    }

    return ok ? VKD3D_OK : VKD3D_ERROR_OUT_OF_MEMORY;
}

static void sm5_collect_ssa_reads(const struct vsir_src_operand *src, uint8_t *masks, unsigned int ssa_count)
{
    unsigned int i;

    for (i = 0; i < src->reg.idx_count; ++i)
    {
        if (src->reg.idx[i].rel_addr)
            sm5_collect_ssa_reads(src->reg.idx[i].rel_addr, masks, ssa_count);
    }
    if (src->reg.type != VSIR_REGISTER_SSA || src->reg.idx[0].offset >= ssa_count)
        return;
    if (src->reg.dimension != VSIR_DIMENSION_VEC4)
    {
        masks[src->reg.idx[0].offset] |= VKD3DSP_WRITEMASK_0;
        return;
    }
    for (i = 0; i < VKD3D_VEC4_SIZE; ++i)
        masks[src->reg.idx[0].offset] |= VKD3DSP_WRITEMASK_0 << vsir_swizzle_get_component(src->swizzle, i);
}

/* Buffer loads write only the components the program reads: a raw or structured load of four components
 * from the end of a buffer or structure would read past it. */
static enum vkd3d_result sm5_narrow_buffer_loads(struct vsir_program *program, struct vsir_transformation_context *ctx)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct vkd3d_shader_instruction *ins;
    unsigned int i;
    uint8_t *masks;

    if (!program->ssa_count)
        return VKD3D_OK;
    if (!(masks = vkd3d_calloc(program->ssa_count, sizeof(*masks))))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        for (i = 0; i < ins->src_count; ++i)
            sm5_collect_ssa_reads(&ins->src[i], masks, program->ssa_count);
    }

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        struct vsir_dst_operand *dst;

        if (ins->opcode != VSIR_OP_LD_RAW && ins->opcode != VSIR_OP_LD_STRUCTURED)
            continue;
        dst = &ins->dst[0];
        if (dst->reg.type != VSIR_REGISTER_SSA || dst->reg.dimension != VSIR_DIMENSION_VEC4
                || dst->reg.idx[0].offset >= program->ssa_count || !(dst->write_mask & masks[dst->reg.idx[0].offset]))
            continue;
        dst->write_mask &= masks[dst->reg.idx[0].offset];
    }

    vkd3d_free(masks);
    return VKD3D_OK;
}

static enum vkd3d_result sm5_lower_instructions(struct vsir_program *program, struct vsir_transformation_context *ctx)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct sm5_lowering l = {.program = program, .it = &it};
    struct vkd3d_shader_instruction *ins;
    enum vkd3d_result ret;

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        if ((ret = sm5_lower_instruction(&l, ctx)) < 0)
            return ret;
    }

    return VKD3D_OK;
}

struct sm5_power
{
    /* exponent * log(x); an exponent of 0 for none. */
    struct vsir_src_operand x;
    float exponent;
};

static bool sm5_is_small_whole_number(float value)
{
    unsigned int n;

    if (!(value >= 2.0f && value <= 16.0f) || value != (n = value))
        return false;
    /* The multiplications it takes. */
    return vkd3d_log2i(n) + vkd3d_popcount(n) - 1 <= 4;
}

/* pow(x, n) is exp(n * log(x)) in DXIL. Multiplications do the same for a small whole n, without two operations that
 * GPUs do slowly: for 0 and infinity the results are equal, for other x >= 0 they differ in rounding. log() of x < 0
 * isn't a number; multiplications give x to the power of n, as Microsoft's shader model 5 compiler has it. A precise
 * product keeps its instructions. */
static enum vkd3d_result sm5_lower_whole_powers(struct vsir_program *program, struct vsir_transformation_context *ctx)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct sm5_lowering l = {.program = program, .it = &it};
    const unsigned int ssa_count = program->ssa_count;
    struct vkd3d_shader_instruction *ins;
    struct sm5_power *powers, *power;
    unsigned int i, n;

    if (!ssa_count)
        return VKD3D_OK;
    if (!(powers = vkd3d_calloc(ssa_count, sizeof(*powers))))
        return VKD3D_ERROR_OUT_OF_MEMORY;

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        struct vsir_src_operand base, result;
        bool ok = true, any = false;

        if ((ins->opcode != VSIR_OP_LOG && ins->opcode != VSIR_OP_MUL && ins->opcode != VSIR_OP_EXP)
                || ins->predicate || ins->dst_count != 1 || ins->dst[0].modifiers || ins->dst[0].shift
                || ins->dst[0].reg.type != VSIR_REGISTER_SSA || ins->dst[0].reg.dimension != VSIR_DIMENSION_SCALAR
                || ins->dst[0].reg.data_type != VSIR_DATA_F32 || ins->flags & VKD3DSI_PRECISE_XYZW
                || ins->dst[0].reg.idx[0].offset >= ssa_count)
            continue;
        power = &powers[ins->dst[0].reg.idx[0].offset];

        if (ins->opcode == VSIR_OP_LOG)
        {
            if (!is_read_only(program, ins->src[0].reg.type))
                continue;
            power->x = ins->src[0];
            power->exponent = 1.0f;
            continue;
        }

        if (ins->opcode == VSIR_OP_MUL)
        {
            for (i = 0; i < 2; ++i)
            {
                const struct vsir_src_operand *log = &ins->src[i], *constant = &ins->src[!i];

                if (log->reg.type == VSIR_REGISTER_SSA && !log->modifiers && log->reg.idx[0].offset < ssa_count
                        && powers[log->reg.idx[0].offset].exponent == 1.0f
                        && constant->reg.type == VSIR_REGISTER_IMMCONST && !constant->modifiers
                        && sm5_is_small_whole_number(constant->reg.u.immconst_f32[0]))
                {
                    power->x = powers[log->reg.idx[0].offset].x;
                    power->exponent = constant->reg.u.immconst_f32[0];
                    break;
                }
            }
            continue;
        }

        if (ins->src[0].reg.type != VSIR_REGISTER_SSA || ins->src[0].modifiers
                || ins->src[0].reg.idx[0].offset >= ssa_count
                || powers[ins->src[0].reg.idx[0].offset].exponent < 2.0f)
            continue;

        power = &powers[ins->src[0].reg.idx[0].offset];
        l.location = ins->location;
        base = power->x;
        for (n = power->exponent; ok && n; n >>= 1)
        {
            if (n & 1)
            {
                if (any)
                    ok = sm5_emit_op2(&l, VSIR_OP_MUL, VSIR_DATA_F32, &result, result, base);
                else
                    result = base;
                any = true;
            }
            if (ok && n > 1)
                ok = sm5_emit_op2(&l, VSIR_OP_MUL, VSIR_DATA_F32, &base, base, base);
        }
        if (!ok || !sm5_finish1(&l, VSIR_OP_MOV, result))
        {
            vkd3d_free(powers);
            return VKD3D_ERROR_OUT_OF_MEMORY;
        }
    }

    vkd3d_free(powers);
    return VKD3D_OK;
}

/* I/O. A DXIL operand names an I/O register by signature element (its last index), preceded by the control
 * point or vertex in the inputs of hull, domain and geometry shaders and in the outputs of hull shaders,
 * preceded by the row within an element of several rows (and within tessellation factors). */
enum sm5_io_file
{
    SM5_IO_INPUT,
    SM5_IO_OUTPUT,
    SM5_IO_PATCH_CONSTANT,
    SM5_IO_FILE_COUNT,
};

#define SM5_ELEMENT_USED    0x1
#define SM5_ELEMENT_INDEXED 0x2

/* A hull shader phase, or the whole program of another shader: the I/O it uses and where its
 * declarations go. */
struct sm5_io_segment
{
    size_t dcl_idx;
    enum vkd3d_shader_opcode phase;
    struct vkd3d_shader_location location;
    uint8_t *elements[SM5_IO_FILE_COUNT];
    bool registers[VSIR_REGISTER_TYPE_COUNT];
};

struct sm5_dcls
{
    struct vkd3d_shader_instruction *instructions;
    size_t count, capacity;
};

static struct vkd3d_shader_instruction *sm5_dcls_add(struct sm5_dcls *dcls,
        const struct vkd3d_shader_location *location, enum vkd3d_shader_opcode opcode)
{
    struct vkd3d_shader_instruction *ins;

    if (!vkd3d_array_reserve((void **)&dcls->instructions, &dcls->capacity, dcls->count + 1,
            sizeof(*dcls->instructions)))
        return NULL;
    ins = &dcls->instructions[dcls->count++];
    vsir_instruction_init(ins, location, opcode);
    return ins;
}

static struct vsir_signature *sm5_io_signature(struct vsir_program *program, enum sm5_io_file file)
{
    switch (file)
    {
        case SM5_IO_INPUT:
            return &program->input_signature;
        case SM5_IO_OUTPUT:
            return &program->output_signature;
        default:
            return &program->patch_constant_signature;
    }
}

static bool sm5_io_file_from_register(enum vsir_register_type type, enum sm5_io_file *file)
{
    switch (type)
    {
        case VSIR_REGISTER_INPUT:
            *file = SM5_IO_INPUT;
            return true;
        case VSIR_REGISTER_OUTPUT:
            *file = SM5_IO_OUTPUT;
            return true;
        case VSIR_REGISTER_PATCHCONST:
            *file = SM5_IO_PATCH_CONSTANT;
            return true;
        default:
            return false;
    }
}

/* Whether DXIL operands of the file have a control point or vertex index. */
static bool sm5_io_file_is_arrayed(enum vkd3d_shader_type type, enum sm5_io_file file)
{
    if (file == SM5_IO_INPUT)
        return type == VKD3D_SHADER_TYPE_HULL || type == VKD3D_SHADER_TYPE_DOMAIN
                || type == VKD3D_SHADER_TYPE_GEOMETRY;
    return file == SM5_IO_OUTPUT && type == VKD3D_SHADER_TYPE_HULL;
}

static bool sm5_element_has_row(const struct vsir_signature_element *e, enum sm5_io_file file)
{
    return e->register_count > 1
            || (file == SM5_IO_PATCH_CONSTANT && vsir_sysval_semantic_is_tess_factor(e->sysval_semantic));
}

/* The 4.x/5.0 register type of a file in a phase, and whether its operands keep the control point or
 * vertex index: v[vertex][register] in hull and geometry shaders, vicp and vocp in the hull shader fork
 * phase and the domain shader, o in the hull shader control point phase (the output control point is
 * implicit), patch constants as o in the fork phase and vpc in the domain shader. */
static enum vsir_register_type sm5_io_register_type(enum vkd3d_shader_type type,
        enum vkd3d_shader_opcode phase, enum sm5_io_file file, bool *arrayed)
{
    bool fork = type == VKD3D_SHADER_TYPE_HULL && phase != VSIR_OP_HS_CONTROL_POINT_PHASE;

    *arrayed = false;
    switch (file)
    {
        case SM5_IO_INPUT:
            *arrayed = sm5_io_file_is_arrayed(type, file);
            return type == VKD3D_SHADER_TYPE_DOMAIN || fork ? VSIR_REGISTER_INCONTROLPOINT : VSIR_REGISTER_INPUT;

        case SM5_IO_OUTPUT:
            *arrayed = fork;
            return fork ? VSIR_REGISTER_OUTCONTROLPOINT : VSIR_REGISTER_OUTPUT;

        default:
            return type == VKD3D_SHADER_TYPE_HULL ? VSIR_REGISTER_OUTPUT : VSIR_REGISTER_PATCHCONST;
    }
}

/* An SM6 I/O operand as an SM4 one; source swizzles are relative to the element's first component in SM6. */
static enum vkd3d_result sm5_io_operand(struct vsir_program *program, struct sm5_io_segment *segment,
        struct vsir_operand *reg, uint32_t *swizzle, struct vsir_transformation_context *ctx,
        const struct vkd3d_shader_instruction *ins)
{
    enum vkd3d_shader_type type = program->shader_version.type;
    struct vsir_register_index vertex = {0}, row = {0};
    unsigned int count, component, element, i;
    const struct vsir_signature_element *e;
    struct vsir_signature *signature;
    bool has_vertex, has_row, keep;
    uint32_t new_swizzle = 0;
    enum sm5_io_file file;

    if (!sm5_io_file_from_register(reg->type, &file))
        return VKD3D_OK;
    signature = sm5_io_signature(program, file);
    if (!reg->idx_count || (element = reg->idx[reg->idx_count - 1].offset) >= signature->element_count)
    {
        vkd3d_shader_error(ctx->message_context, &ins->location, VKD3D_SHADER_ERROR_TPF_INVALID_IO_REGISTER,
                "Invalid I/O operand of register type %#x.", reg->type);
        return VKD3D_ERROR_INVALID_SHADER;
    }
    e = &signature->elements[element];
    has_vertex = sm5_io_file_is_arrayed(type, file);
    has_row = sm5_element_has_row(e, file);
    count = has_vertex + has_row + 1;
    if (reg->idx_count != count)
    {
        vkd3d_shader_error(ctx->message_context, &ins->location, VKD3D_SHADER_ERROR_TPF_INVALID_IO_REGISTER,
                "I/O operand of register type %#x has %u indices, expected %u.", reg->type, reg->idx_count, count);
        return VKD3D_ERROR_INVALID_SHADER;
    }
    if (has_row)
        row = reg->idx[0];
    if (has_vertex)
        vertex = reg->idx[has_row];

    segment->elements[file][element] |= SM5_ELEMENT_USED;
    if (row.rel_addr)
        segment->elements[file][element] |= SM5_ELEMENT_INDEXED;

    reg->type = sm5_io_register_type(type, segment->phase, file, &keep);
    i = 0;
    if (keep)
        reg->idx[i++] = vertex;
    reg->idx[i].offset = e->register_index + row.offset;
    reg->idx[i].rel_addr = row.rel_addr;
    reg->idx[i].is_in_bounds = false;
    reg->idx_count = i + 1;
    reg->dimension = VSIR_DIMENSION_VEC4;

    if (swizzle && (component = vsir_write_mask_get_component_idx(e->mask)))
    {
        for (i = 0; i < VKD3D_VEC4_SIZE; ++i)
            vsir_swizzle_set_component(&new_swizzle, i,
                    min(vsir_swizzle_get_component(*swizzle, i) + component, 3));
        *swizzle = new_swizzle;
    }
    return VKD3D_OK;
}

static enum vkd3d_shader_input_sysval_semantic sm5_siv_from_sysval(enum vkd3d_shader_sysval_semantic sysval,
        unsigned int row)
{
    switch (sysval)
    {
        case VKD3D_SHADER_SV_POSITION: return VKD3D_SIV_POSITION;
        case VKD3D_SHADER_SV_CLIP_DISTANCE: return VKD3D_SIV_CLIP_DISTANCE;
        case VKD3D_SHADER_SV_CULL_DISTANCE: return VKD3D_SIV_CULL_DISTANCE;
        case VKD3D_SHADER_SV_RENDER_TARGET_ARRAY_INDEX: return VKD3D_SIV_RENDER_TARGET_ARRAY_INDEX;
        case VKD3D_SHADER_SV_VIEWPORT_ARRAY_INDEX: return VKD3D_SIV_VIEWPORT_ARRAY_INDEX;
        case VKD3D_SHADER_SV_VERTEX_ID: return VKD3D_SIV_VERTEX_ID;
        case VKD3D_SHADER_SV_PRIMITIVE_ID: return VKD3D_SIV_PRIMITIVE_ID;
        case VKD3D_SHADER_SV_INSTANCE_ID: return VKD3D_SIV_INSTANCE_ID;
        case VKD3D_SHADER_SV_IS_FRONT_FACE: return VKD3D_SIV_IS_FRONT_FACE;
        case VKD3D_SHADER_SV_SAMPLE_INDEX: return VKD3D_SIV_SAMPLE_INDEX;
        case VKD3D_SHADER_SV_TESS_FACTOR_QUADEDGE: return VKD3D_SIV_QUAD_U0_TESS_FACTOR + min(row, 3);
        case VKD3D_SHADER_SV_TESS_FACTOR_QUADINT: return VKD3D_SIV_QUAD_U_INNER_TESS_FACTOR + min(row, 1);
        case VKD3D_SHADER_SV_TESS_FACTOR_TRIEDGE: return VKD3D_SIV_TRIANGLE_U_TESS_FACTOR + min(row, 2);
        case VKD3D_SHADER_SV_TESS_FACTOR_TRIINT: return VKD3D_SIV_TRIANGLE_INNER_TESS_FACTOR;
        case VKD3D_SHADER_SV_TESS_FACTOR_LINEDET: return VKD3D_SIV_LINE_DETAIL_TESS_FACTOR;
        case VKD3D_SHADER_SV_TESS_FACTOR_LINEDEN: return VKD3D_SIV_LINE_DENSITY_TESS_FACTOR;
        default: return VKD3D_SIV_NONE;
    }
}

/* The declaration opcode of an element in a 4.x/5.0 register file, as the HLSL compiler chooses it. */
static enum vkd3d_shader_opcode sm5_io_dcl_opcode(enum vkd3d_shader_type type, enum vsir_register_type reg_type,
        const struct vsir_signature_element *e)
{
    enum vkd3d_shader_sysval_semantic sysval = e->sysval_semantic;
    bool siv = sm5_siv_from_sysval(sysval, 0) != VKD3D_SIV_NONE;
    bool pixel = type == VKD3D_SHADER_TYPE_PIXEL;

    switch (reg_type)
    {
        case VSIR_REGISTER_OUTPUT:
            if (pixel || !siv || (type == VKD3D_SHADER_TYPE_HULL && !vsir_sysval_semantic_is_tess_factor(sysval)))
                return VSIR_OP_DCL_OUTPUT;
            if (type == VKD3D_SHADER_TYPE_GEOMETRY
                    && (sysval == VKD3D_SHADER_SV_PRIMITIVE_ID || sysval == VKD3D_SHADER_SV_IS_FRONT_FACE))
                return VSIR_OP_DCL_OUTPUT_SGV;
            return VSIR_OP_DCL_OUTPUT_SIV;

        case VSIR_REGISTER_INCONTROLPOINT:
        case VSIR_REGISTER_OUTCONTROLPOINT:
            return VSIR_OP_DCL_INPUT;

        case VSIR_REGISTER_PATCHCONST:
            return siv ? VSIR_OP_DCL_INPUT_SIV : VSIR_OP_DCL_INPUT;

        default:
            break;
    }

    if (type == VKD3D_SHADER_TYPE_HULL)
        return VSIR_OP_DCL_INPUT;
    if (type == VKD3D_SHADER_TYPE_GEOMETRY)
        return !siv || sysval == VKD3D_SHADER_SV_PRIMITIVE_ID ? VSIR_OP_DCL_INPUT : VSIR_OP_DCL_INPUT_SIV;

    switch (sysval)
    {
        case VKD3D_SHADER_SV_NONE:
        case VKD3D_SHADER_SV_TARGET:
            return pixel ? VSIR_OP_DCL_INPUT_PS : VSIR_OP_DCL_INPUT;

        case VKD3D_SHADER_SV_PRIMITIVE_ID:
        case VKD3D_SHADER_SV_INSTANCE_ID:
        case VKD3D_SHADER_SV_IS_FRONT_FACE:
        case VKD3D_SHADER_SV_SAMPLE_INDEX:
        case VKD3D_SHADER_SV_VERTEX_ID:
            return pixel ? VSIR_OP_DCL_INPUT_PS_SGV : VSIR_OP_DCL_INPUT_SGV;

        default:
            return pixel ? VSIR_OP_DCL_INPUT_PS_SIV : VSIR_OP_DCL_INPUT_SIV;
    }
}

/* Elements whose values live in a register of their own type (oDepth, oMask, vCoverage, vPrim...) have
 * the register index UINT_MAX in a DXIL signature, as in a DXBC one, and the DXIL parser declares them.
 * SV_SampleIndex also has UINT_MAX but is read from an input register in 4.x/5.0; it gets a free one. */
static bool sm5_element_has_io_register(const struct vsir_signature_element *e, bool output)
{
    return e->register_index != UINT_MAX || (!output && e->sysval_semantic == VKD3D_SHADER_SV_SAMPLE_INDEX);
}

static void sm5_assign_free_registers(struct vsir_signature *signature, bool output)
{
    unsigned int i, next = 0;

    for (i = 0; i < signature->element_count; ++i)
    {
        const struct vsir_signature_element *e = &signature->elements[i];

        if (e->register_index != UINT_MAX)
            next = max(next, e->register_index + max(e->register_count, 1));
    }
    for (i = 0; i < signature->element_count; ++i)
    {
        struct vsir_signature_element *e = &signature->elements[i];

        if (e->register_index == UINT_MAX && sm5_element_has_io_register(e, output))
        {
            e->register_index = next++;
            e->register_count = 1;
            e->target_location = e->register_index;
        }
    }
}

/* DXIL numbers SV_ClipDistance and SV_CullDistance elements freely; in shader model 4.x/5.0 bytecode the
 * semantic index of such an element is that of the register holding it among the registers holding that
 * system value (0 for the first, 1 for the second). */
static void sm5_renumber_clip_cull_elements(struct vsir_signature *signature)
{
    static const enum vkd3d_shader_sysval_semantic sysvals[] =
            {VKD3D_SHADER_SV_CLIP_DISTANCE, VKD3D_SHADER_SV_CULL_DISTANCE};
    unsigned int i, j, k, rank;

    for (k = 0; k < ARRAY_SIZE(sysvals); ++k)
    {
        for (i = 0; i < signature->element_count; ++i)
        {
            struct vsir_signature_element *e = &signature->elements[i];

            if (e->sysval_semantic != sysvals[k] || e->register_index == UINT_MAX)
                continue;
            /* The number of other registers below this one that hold the system value. */
            for (j = 0, rank = 0; j < signature->element_count; ++j)
            {
                const struct vsir_signature_element *f = &signature->elements[j];
                unsigned int l;
                bool counted = false;

                if (f->sysval_semantic != sysvals[k] || f->register_index == UINT_MAX
                        || f->register_index >= e->register_index)
                    continue;
                for (l = 0; l < j; ++l)
                {
                    if (signature->elements[l].sysval_semantic == sysvals[k]
                            && signature->elements[l].register_index == f->register_index)
                        counted = true;
                }
                if (!counted)
                    ++rank;
            }
            e->semantic_index = rank;
        }
    }
}

/* The declarations of an element (one per row), and its index range if the program indexes it. */
static enum vkd3d_result sm5_declare_element(struct vsir_program *program, struct sm5_dcls *dcls,
        const struct sm5_io_segment *segment, enum sm5_io_file file, unsigned int element)
{
    const struct vsir_signature_element *e = &sm5_io_signature(program, file)->elements[element];
    enum vkd3d_shader_type type = program->shader_version.type;
    unsigned int row, rows = max(e->register_count, 1), vertex_count = 0;
    struct vkd3d_shader_instruction *ins;
    enum vkd3d_shader_opcode opcode;
    enum vsir_register_type reg_type;
    struct vsir_dst_operand *dst;
    bool arrayed;

    if (!sm5_element_has_io_register(e, file == SM5_IO_OUTPUT))
        return VKD3D_OK;

    reg_type = sm5_io_register_type(type, segment->phase, file, &arrayed);
    if (arrayed)
        vertex_count = reg_type == VSIR_REGISTER_OUTCONTROLPOINT
                ? program->output_control_point_count : program->input_control_point_count;
    opcode = sm5_io_dcl_opcode(type, reg_type, e);

    for (row = 0; row < rows; ++row)
    {
        if (!(ins = sm5_dcls_add(dcls, &segment->location, opcode)))
            return VKD3D_ERROR_OUT_OF_MEMORY;
        if (opcode == VSIR_OP_DCL_INPUT || opcode == VSIR_OP_DCL_INPUT_PS || opcode == VSIR_OP_DCL_OUTPUT)
        {
            dst = &ins->declaration.dst;
        }
        else
        {
            dst = &ins->declaration.register_semantic.reg;
            ins->declaration.register_semantic.sysval_semantic = sm5_siv_from_sysval(e->sysval_semantic, row);
        }
        vsir_dst_operand_init(dst, reg_type, vsir_data_type_from_component_type(e->component_type), 1 + arrayed);
        dst->reg.idx[0].offset = vertex_count;
        dst->reg.idx[arrayed].offset = e->register_index + row;
        dst->reg.dimension = VSIR_DIMENSION_VEC4;
        dst->write_mask = e->mask;

        if (opcode == VSIR_OP_DCL_INPUT_PS || opcode == VSIR_OP_DCL_INPUT_PS_SIV)
        {
            ins->flags = e->interpolation_mode;
            if (ins->flags == VKD3DSIM_NONE)
                ins->flags = e->component_type == VKD3D_SHADER_COMPONENT_FLOAT
                        ? VKD3DSIM_LINEAR : VKD3DSIM_CONSTANT;
        }
    }

    if (segment->elements[file][element] & SM5_ELEMENT_INDEXED)
    {
        struct vsir_dst_operand first = *dst;

        first.reg.idx[arrayed].offset = e->register_index;
        if (!(ins = sm5_dcls_add(dcls, &segment->location, VSIR_OP_DCL_INDEX_RANGE)))
            return VKD3D_ERROR_OUT_OF_MEMORY;
        ins->declaration.index_range.dst = first;
        ins->declaration.index_range.register_count = rows;
    }

    return VKD3D_OK;
}

/* Which elements of each file a segment declares: all inputs and outputs, except in the hull shader fork
 * phase, which declares the control point inputs and outputs it reads, and all patch constants. */
static bool sm5_segment_declares(const struct vsir_program *program, const struct sm5_io_segment *segment,
        enum sm5_io_file file, unsigned int element)
{
    enum vkd3d_shader_type type = program->shader_version.type;

    if (type == VKD3D_SHADER_TYPE_HULL)
    {
        if (segment->phase == VSIR_OP_HS_CONTROL_POINT_PHASE)
            return file != SM5_IO_PATCH_CONSTANT;
        if (file == SM5_IO_PATCH_CONSTANT)
            return true;
        return segment->elements[file][element] & SM5_ELEMENT_USED;
    }
    if (file == SM5_IO_PATCH_CONSTANT)
        return type == VKD3D_SHADER_TYPE_DOMAIN;
    return true;
}

static enum vkd3d_result sm5_declare_segment_io(struct vsir_program *program, struct sm5_dcls *dcls,
        const struct sm5_io_segment *segment, uint32_t streams)
{
    struct vkd3d_shader_instruction *ins;
    const struct vsir_signature *signature;
    unsigned int i, stream;
    enum vkd3d_result ret;
    enum sm5_io_file file;

    for (file = 0; file < SM5_IO_FILE_COUNT; ++file)
    {
        signature = sm5_io_signature(program, file);

        if (file == SM5_IO_OUTPUT && program->shader_version.type == VKD3D_SHADER_TYPE_GEOMETRY && streams > 1)
        {
            /* Each stream's outputs follow its declaration. */
            for (stream = 0; stream < 32; ++stream)
            {
                if (!(streams & (1u << stream)))
                    continue;
                if (!(ins = sm5_dcls_add(dcls, &segment->location, VSIR_OP_DCL_STREAM)))
                    return VKD3D_ERROR_OUT_OF_MEMORY;
                if (!vsir_instruction_init_with_params(program, ins, &segment->location, VSIR_OP_DCL_STREAM, 0, 1))
                    return VKD3D_ERROR_OUT_OF_MEMORY;
                vsir_src_operand_init(&ins->src[0], VSIR_REGISTER_STREAM, VSIR_DATA_UNUSED, 1);
                ins->src[0].reg.dimension = VSIR_DIMENSION_NONE;
                ins->src[0].reg.idx[0].offset = stream;
                for (i = 0; i < signature->element_count; ++i)
                {
                    if (signature->elements[i].stream_index == stream
                            && (ret = sm5_declare_element(program, dcls, segment, file, i)) < 0)
                        return ret;
                }
            }
            continue;
        }

        for (i = 0; i < signature->element_count; ++i)
        {
            if (sm5_segment_declares(program, segment, file, i)
                    && (ret = sm5_declare_element(program, dcls, segment, file, i)) < 0)
                return ret;
        }
    }

    return VKD3D_OK;
}

/* One signature element per register, as a DXBC signature has them. */
static enum vkd3d_result sm5_expand_signature(struct vsir_signature *signature)
{
    struct vsir_signature_element *elements;
    unsigned int i, row, count = 0;

    for (i = 0; i < signature->element_count; ++i)
        count += max(signature->elements[i].register_count, 1);
    if (count == signature->element_count)
        return VKD3D_OK;

    if (!(elements = vkd3d_calloc(count, sizeof(*elements))))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    for (i = 0, count = 0; i < signature->element_count; ++i)
    {
        const struct vsir_signature_element *e = &signature->elements[i];

        for (row = 0; row < max(e->register_count, 1); ++row, ++count)
        {
            elements[count] = *e;
            elements[count].sort_index = count;
            elements[count].register_count = 1;
            elements[count].register_index = e->register_index + row;
            elements[count].target_location = e->register_index + row;
            elements[count].semantic_index = e->semantic_index + row;
            if (!(elements[count].semantic_name = vkd3d_strdup(e->semantic_name)))
            {
                while (count--)
                    vsir_signature_element_cleanup(&elements[count]);
                vkd3d_free(elements);
                return VKD3D_ERROR_OUT_OF_MEMORY;
            }
        }
    }

    vsir_signature_cleanup(signature);
    signature->elements = elements;
    signature->elements_capacity = count;
    signature->element_count = count;
    return VKD3D_OK;
}

/* Operand dimensions as the 4.x/5.0 encoding and the HLSL compiler have them. */
static void sm5_fix_operand(struct vsir_operand *reg, bool atomic_dst)
{
    unsigned int i;

    for (i = 0; i < reg->idx_count; ++i)
    {
        if (reg->idx[i].rel_addr)
            sm5_fix_operand(&reg->idx[i].rel_addr->reg, false);
    }

    switch (reg->type)
    {
        case VSIR_REGISTER_UNDEF:
            reg->type = VSIR_REGISTER_IMMCONST;
            reg->idx_count = 0;
            memset(&reg->u, 0, sizeof(reg->u));
            if (reg->dimension == VSIR_DIMENSION_NONE)
                reg->dimension = VSIR_DIMENSION_SCALAR;
            break;

        case VSIR_REGISTER_IMMCONST:
            if (reg->data_type == VSIR_DATA_BOOL)
            {
                for (i = 0; i < VKD3D_VEC4_SIZE; ++i)
                    reg->u.immconst_u32[i] = reg->u.immconst_u32[i] ? ~0u : 0;
                reg->data_type = VSIR_DATA_U32;
            }
            break;

        case VSIR_REGISTER_SAMPLER:
        case VSIR_REGISTER_NULL:
        case VSIR_REGISTER_STREAM:
        case VSIR_REGISTER_LABEL:
            reg->dimension = VSIR_DIMENSION_NONE;
            break;

        case VSIR_REGISTER_GROUPSHAREDMEM:
            /* The address is a separate operand; g# has one index. */
            reg->idx_count = 1;
            /* fall through */
        case VSIR_REGISTER_UAV:
            reg->dimension = atomic_dst ? VSIR_DIMENSION_NONE : VSIR_DIMENSION_VEC4;
            break;

        case VSIR_REGISTER_SSA:
        case VSIR_REGISTER_TEMP:
            break;

        default:
            reg->dimension = shader_sm4_is_scalar_register(reg) ? VSIR_DIMENSION_SCALAR : VSIR_DIMENSION_VEC4;
            break;
    }
}

static bool sm5_is_gather(enum vkd3d_shader_opcode opcode)
{
    switch (opcode)
    {
        case VSIR_OP_GATHER4:
        case VSIR_OP_GATHER4_C:
        case VSIR_OP_GATHER4_C_S:
        case VSIR_OP_GATHER4_PO:
        case VSIR_OP_GATHER4_PO_C:
        case VSIR_OP_GATHER4_PO_C_S:
        case VSIR_OP_GATHER4_PO_S:
        case VSIR_OP_GATHER4_S:
            return true;
        default:
            return false;
    }
}

static bool sm5_is_atomic(enum vkd3d_shader_opcode opcode)
{
    switch (opcode)
    {
        case VSIR_OP_ATOMIC_AND:
        case VSIR_OP_ATOMIC_CMP_STORE:
        case VSIR_OP_ATOMIC_IADD:
        case VSIR_OP_ATOMIC_IMAX:
        case VSIR_OP_ATOMIC_IMIN:
        case VSIR_OP_ATOMIC_OR:
        case VSIR_OP_ATOMIC_UMAX:
        case VSIR_OP_ATOMIC_UMIN:
        case VSIR_OP_ATOMIC_XOR:
        case VSIR_OP_IMM_ATOMIC_AND:
        case VSIR_OP_IMM_ATOMIC_CMP_EXCH:
        case VSIR_OP_IMM_ATOMIC_EXCH:
        case VSIR_OP_IMM_ATOMIC_IADD:
        case VSIR_OP_IMM_ATOMIC_IMAX:
        case VSIR_OP_IMM_ATOMIC_IMIN:
        case VSIR_OP_IMM_ATOMIC_OR:
        case VSIR_OP_IMM_ATOMIC_UMAX:
        case VSIR_OP_IMM_ATOMIC_UMIN:
        case VSIR_OP_IMM_ATOMIC_XOR:
            return true;
        default:
            return false;
    }
}

/* The immediate constant buffers of the program as the single 4-component one of 4.x/5.0. */
static enum vkd3d_result sm5_merge_icbs(struct vsir_program *program, struct vsir_transformation_context *ctx)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct vkd3d_shader_immediate_constant_buffer *merged;
    struct vkd3d_shader_instruction *ins, *first = NULL;
    unsigned int *bases, i, j, k, total = 0, max_id = 0;

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        if (ins->opcode == VSIR_OP_DCL_IMMEDIATE_CONSTANT_BUFFER && ins->declaration.icb)
        {
            total += ins->declaration.icb->element_count;
            max_id = max(max_id, ins->declaration.icb->register_idx + 1);
        }
    }
    if (!total)
        return VKD3D_OK;
    if (total > 4096)
        return sm5_error(ctx, &ctx->null_location, false, "an immediate constant buffer of more than 4096 vectors");

    if (!(bases = vkd3d_calloc(max_id, sizeof(*bases))))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    if (!(merged = vkd3d_calloc(1, offsetof(struct vkd3d_shader_immediate_constant_buffer,
            data[total * VKD3D_VEC4_SIZE]))))
    {
        vkd3d_free(bases);
        return VKD3D_ERROR_OUT_OF_MEMORY;
    }
    merged->data_type = VSIR_DATA_F32;
    merged->component_count = VKD3D_VEC4_SIZE;
    merged->element_count = total;
    if (!vsir_program_add_icb(program, merged))
    {
        vkd3d_free(merged);
        vkd3d_free(bases);
        return VKD3D_ERROR_OUT_OF_MEMORY;
    }

    total = 0;
    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        const struct vkd3d_shader_immediate_constant_buffer *icb;

        if (ins->opcode != VSIR_OP_DCL_IMMEDIATE_CONSTANT_BUFFER)
            continue;
        if (!(icb = ins->declaration.icb))
        {
            vkd3d_shader_instruction_make_nop(ins);
            continue;
        }
        bases[icb->register_idx] = total;
        for (j = 0; j < icb->element_count; ++j, ++total)
        {
            for (k = 0; k < icb->component_count && k < VKD3D_VEC4_SIZE && !icb->is_null; ++k)
                merged->data[total * VKD3D_VEC4_SIZE + k] = icb->data[j * icb->component_count + k];
        }
        if (first)
        {
            vkd3d_shader_instruction_make_nop(ins);
        }
        else
        {
            first = ins;
            ins->declaration.icb = merged;
        }
    }

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        for (i = 0; i < ins->src_count; ++i)
        {
            struct vsir_operand *reg = &ins->src[i].reg;

            if (reg->type != VSIR_REGISTER_IMMCONSTBUFFER || reg->idx_count != 2)
                continue;
            reg->idx[0].rel_addr = reg->idx[1].rel_addr;
            reg->idx[0].offset = (reg->idx[0].offset < max_id ? bases[reg->idx[0].offset] : 0) + reg->idx[1].offset;
            reg->idx_count = 1;
        }
    }

    vkd3d_free(bases);
    return VKD3D_OK;
}

/* Initialisers of indexable temps as stores at the start of the program. */
/* Indexable temps declared in the code (function-local arrays) are declared at the start, with the other
 * declarations, as 4.x/5.0 bytecode has them. */
static enum vkd3d_result sm5_hoist_indexable_temps(struct vsir_program *program)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct vkd3d_shader_instruction *ins, *dcls = NULL;
    size_t count = 0, capacity = 0, i;
    bool in_code = false;

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        if (ins->opcode == VSIR_OP_NOP)
            continue;
        if (!vsir_instruction_is_dcl(ins))
        {
            in_code = true;
            continue;
        }
        if (!in_code || ins->opcode != VSIR_OP_DCL_INDEXABLE_TEMP)
            continue;
        if (!vkd3d_array_reserve((void **)&dcls, &capacity, count + 1, sizeof(*dcls)))
        {
            vkd3d_free(dcls);
            return VKD3D_ERROR_OUT_OF_MEMORY;
        }
        dcls[count++] = *ins;
        vkd3d_shader_instruction_make_nop(ins);
    }
    if (!count)
        return VKD3D_OK;

    vsir_program_iterator_head(&it);
    if (!(ins = vsir_program_iterator_insert_before_and_move(&it, count)))
    {
        vkd3d_free(dcls);
        return VKD3D_ERROR_OUT_OF_MEMORY;
    }
    for (i = 0; i < count; ++i)
    {
        *vsir_program_iterator_current(&it) = dcls[i];
        vsir_program_iterator_next(&it);
    }
    vkd3d_free(dcls);
    return VKD3D_OK;
}

static enum vkd3d_result sm5_initialise_indexable_temps(struct vsir_program *program)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions), code_it;
    const struct vkd3d_shader_indexable_temp *temp;
    struct vkd3d_shader_instruction *ins, *mov;
    unsigned int count = 0, j, k;

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        if (ins->opcode == VSIR_OP_DCL_INDEXABLE_TEMP && ins->declaration.indexable_temp.initialiser)
            count += ins->declaration.indexable_temp.register_size;
    }
    if (!count)
        return VKD3D_OK;

    code_it = vsir_program_iterator(&program->instructions);
    for (ins = vsir_program_iterator_head(&code_it); ins && vsir_instruction_is_dcl(ins);)
        ins = vsir_program_iterator_next(&code_it);
    if (!ins)
        return VKD3D_OK;

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        const struct vkd3d_shader_immediate_constant_buffer *icb;
        struct vkd3d_shader_indexable_temp copy;
        struct vsir_program_iterator new_it;

        if (ins->opcode != VSIR_OP_DCL_INDEXABLE_TEMP || !(icb = ins->declaration.indexable_temp.initialiser))
            continue;
        copy = ins->declaration.indexable_temp;
        temp = &copy;
        for (j = 0; j < temp->register_size; ++j)
        {
            struct vkd3d_shader_location location = ins->location;

            if (!(mov = vsir_program_iterator_insert_before(&code_it, &new_it, 1)))
                return VKD3D_ERROR_OUT_OF_MEMORY;
            if (!vsir_instruction_init_with_params(program, mov, &location, VSIR_OP_MOV, 1, 1))
                return VKD3D_ERROR_OUT_OF_MEMORY;
            vsir_dst_operand_init(&mov->dst[0], VSIR_REGISTER_IDXTEMP, temp->data_type, 2);
            mov->dst[0].reg.idx[0].offset = temp->register_idx;
            mov->dst[0].reg.idx[1].offset = j;
            mov->dst[0].reg.dimension = VSIR_DIMENSION_VEC4;
            mov->dst[0].write_mask = vkd3d_write_mask_from_component_count(temp->component_count);
            vsir_src_operand_init(&mov->src[0], VSIR_REGISTER_IMMCONST, temp->data_type, 0);
            mov->src[0].reg.dimension = temp->component_count > 1 ? VSIR_DIMENSION_VEC4 : VSIR_DIMENSION_SCALAR;
            mov->src[0].swizzle = temp->component_count > 1 ? VKD3D_SHADER_NO_SWIZZLE : 0;
            for (k = 0; k < temp->component_count && k < VKD3D_VEC4_SIZE; ++k)
                mov->src[0].reg.u.immconst_u32[k] = icb->is_null ? 0 : icb->data[j * icb->component_count + k];
            /* Insertion may move the array the declaration is in. */
            ins = vsir_program_iterator_current(&it);
        }
        ins->declaration.indexable_temp.initialiser = NULL;
    }

    return VKD3D_OK;
}

static void sm5_record_registers(struct sm5_io_segment *segment, const struct vsir_operand *reg)
{
    unsigned int i;

    for (i = 0; i < reg->idx_count; ++i)
    {
        if (reg->idx[i].rel_addr)
            sm5_record_registers(segment, &reg->idx[i].rel_addr->reg);
    }
    if (reg->type < VSIR_REGISTER_TYPE_COUNT)
        segment->registers[reg->type] = true;
}

static void sm5_free_segments(struct sm5_io_segment *segments, size_t count)
{
    size_t i, j;

    for (i = 0; i < count; ++i)
    {
        for (j = 0; j < SM5_IO_FILE_COUNT; ++j)
            vkd3d_free(segments[i].elements[j]);
    }
}

static bool sm5_init_segment(struct vsir_program *program, struct sm5_io_segment *segment,
        enum vkd3d_shader_opcode phase, size_t dcl_idx, const struct vkd3d_shader_location *location)
{
    enum sm5_io_file file;

    memset(segment, 0, sizeof(*segment));
    segment->phase = phase;
    segment->dcl_idx = dcl_idx;
    segment->location = *location;
    for (file = 0; file < SM5_IO_FILE_COUNT; ++file)
    {
        if (!(segment->elements[file] = vkd3d_calloc(sm5_io_signature(program, file)->element_count + 1, 1)))
            return false;
    }
    return true;
}

/* The I/O of the program in 4.x/5.0 form, declared at the start of the program or, in a hull shader, of
 * each phase; the DXIL parser declares the registers of their own type (vOutputControlPointID, vPrim...)
 * before the phases of a hull shader, and they move into the phases that use them. */
static enum vkd3d_result sm5_lower_io_and_operands(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    enum vkd3d_shader_type type = program->shader_version.type;
    struct sm5_io_segment segments[4], *segment;
    struct vkd3d_shader_location location = ctx->null_location;
    struct sm5_dcls builtins = {0}, dcls = {0};
    enum vkd3d_result ret = VKD3D_OK;
    struct vkd3d_shader_instruction *ins;
    size_t segment_count = 0, k;
    uint32_t streams = 0;
    unsigned int i;

    sm5_assign_free_registers(&program->input_signature, false);
    sm5_assign_free_registers(&program->output_signature, true);
    sm5_renumber_clip_cull_elements(&program->input_signature);
    sm5_renumber_clip_cull_elements(&program->output_signature);

    if ((ins = vsir_program_iterator_head(&it)))
        location = ins->location;
    if (!sm5_init_segment(program, &segments[segment_count++], VSIR_OP_INVALID, 0, &location))
    {
        ret = VKD3D_ERROR_OUT_OF_MEMORY;
        goto done;
    }
    segment = &segments[0];

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        bool atomic = sm5_is_atomic(ins->opcode);

        switch (ins->opcode)
        {
            case VSIR_OP_HS_CONTROL_POINT_PHASE:
            case VSIR_OP_HS_FORK_PHASE:
            case VSIR_OP_HS_JOIN_PHASE:
                if (segment_count == ARRAY_SIZE(segments))
                {
                    ret = sm5_error(ctx, &ins->location, true, "a hull shader with more than three phases");
                    goto done;
                }
                segment = &segments[segment_count++];
                if (!sm5_init_segment(program, segment, ins->opcode, it.idx + 1, &ins->location))
                {
                    ret = VKD3D_ERROR_OUT_OF_MEMORY;
                    goto done;
                }
                continue;

            case VSIR_OP_DCL_INPUT:
            case VSIR_OP_DCL_OUTPUT:
                sm5_fix_operand(&ins->declaration.dst.reg, false);
                if (type == VKD3D_SHADER_TYPE_HULL && segment == &segments[0])
                {
                    struct vkd3d_shader_instruction *copy;

                    if (!(copy = sm5_dcls_add(&builtins, &ins->location, ins->opcode)))
                    {
                        ret = VKD3D_ERROR_OUT_OF_MEMORY;
                        goto done;
                    }
                    *copy = *ins;
                    vkd3d_shader_instruction_make_nop(ins);
                }
                continue;

            case VSIR_OP_DCL_CONSTANT_BUFFER:
                ins->declaration.cb.src.reg.dimension = VSIR_DIMENSION_VEC4;
                ins->declaration.cb.src.swizzle = VKD3D_SHADER_NO_SWIZZLE;
                continue;

            case VSIR_OP_DCL_TGSM_RAW:
                ins->declaration.tgsm_raw.reg.reg.dimension = VSIR_DIMENSION_NONE;
                ins->declaration.tgsm_raw.reg.reg.idx_count = 1;
                continue;

            case VSIR_OP_DCL_TGSM_STRUCTURED:
                ins->declaration.tgsm_structured.reg.reg.dimension = VSIR_DIMENSION_NONE;
                ins->declaration.tgsm_structured.reg.reg.idx_count = 1;
                continue;

            case VSIR_OP_EMIT_STREAM:
            case VSIR_OP_CUT_STREAM:
                if (ins->src_count && ins->src[0].reg.idx_count && ins->src[0].reg.idx[0].offset < 32)
                    streams |= 1u << ins->src[0].reg.idx[0].offset;
                break;

            default:
                if (vsir_instruction_is_dcl(ins))
                    continue;
                break;
        }

        for (i = 0; i < ins->dst_count; ++i)
        {
            if ((ret = sm5_io_operand(program, segment, &ins->dst[i].reg, NULL, ctx, ins)) < 0)
                goto done;
            sm5_record_registers(segment, &ins->dst[i].reg);
            /* The UAV or TGSM operand of an atomic is the last destination. */
            sm5_fix_operand(&ins->dst[i].reg, atomic && i == ins->dst_count - 1);
            if (ins->dst[i].reg.dimension == VSIR_DIMENSION_NONE)
                ins->dst[i].write_mask = 0;
        }
        for (i = 0; i < ins->src_count; ++i)
        {
            struct vsir_src_operand *src = &ins->src[i];
            enum vsir_dimension dimension;

            if ((ret = sm5_io_operand(program, segment, &src->reg, &src->swizzle, ctx, ins)) < 0)
                goto done;
            sm5_record_registers(segment, &src->reg);
            dimension = src->reg.dimension;
            sm5_fix_operand(&src->reg, ins->opcode == VSIR_OP_IMM_ATOMIC_ALLOC
                    || ins->opcode == VSIR_OP_IMM_ATOMIC_CONSUME);
            /* The sampler operand of a gather selects the component it gathers, with a scalar swizzle. */
            if (src->reg.type == VSIR_REGISTER_SAMPLER && sm5_is_gather(ins->opcode))
                src->reg.dimension = VSIR_DIMENSION_VEC4;
            if (src->reg.dimension == VSIR_DIMENSION_NONE)
                src->swizzle = 0;
            /* A scalar register read as a 4-component one (vGSInstanceID, vThreadIDInGroupFlattened...)
             * selects its first component. */
            else if (dimension == VSIR_DIMENSION_SCALAR && src->reg.dimension == VSIR_DIMENSION_VEC4)
                src->swizzle = vkd3d_shader_create_swizzle(vsir_swizzle_get_component(src->swizzle, 0),
                        vsir_swizzle_get_component(src->swizzle, 0), vsir_swizzle_get_component(src->swizzle, 0),
                        vsir_swizzle_get_component(src->swizzle, 0));
        }
    }

    /* A geometry shader that uses only stream 0 is written with emit and cut, without stream declarations. */
    if (type == VKD3D_SHADER_TYPE_GEOMETRY)
    {
        for (i = 0; i < program->output_signature.element_count; ++i)
        {
            if (program->output_signature.elements[i].stream_index < 32)
                streams |= 1u << program->output_signature.elements[i].stream_index;
        }
        if (streams <= 1)
        {
            for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
            {
                if (ins->opcode == VSIR_OP_EMIT_STREAM || ins->opcode == VSIR_OP_CUT_STREAM)
                {
                    ins->opcode = ins->opcode == VSIR_OP_EMIT_STREAM ? VSIR_OP_EMIT : VSIR_OP_CUT;
                    ins->src_count = 0;
                }
            }
        }
    }

    /* Declarations, from the last segment back, so that the earlier insertion points stay valid. */
    for (k = segment_count; k--;)
    {
        segment = &segments[k];
        dcls.count = 0;
        if (type != VKD3D_SHADER_TYPE_HULL || segment->phase != VSIR_OP_INVALID)
        {
            if ((ret = sm5_declare_segment_io(program, &dcls, segment, streams)) < 0)
                goto done;
        }
        if (segment->phase != VSIR_OP_INVALID)
        {
            for (i = 0; i < builtins.count; ++i)
            {
                const struct vkd3d_shader_instruction *builtin = &builtins.instructions[i];
                struct vkd3d_shader_instruction *copy;

                if (!segment->registers[builtin->declaration.dst.reg.type])
                    continue;
                if (!(copy = sm5_dcls_add(&dcls, &segment->location, builtin->opcode)))
                {
                    ret = VKD3D_ERROR_OUT_OF_MEMORY;
                    goto done;
                }
                *copy = *builtin;
            }
        }
        if (!dcls.count)
            continue;

        it.idx = segment->dcl_idx;
        if (!vsir_program_iterator_insert_before_and_move(&it, dcls.count))
        {
            ret = VKD3D_ERROR_OUT_OF_MEMORY;
            goto done;
        }
        for (i = 0; i < dcls.count; ++i)
        {
            *vsir_program_iterator_current(&it) = dcls.instructions[i];
            vsir_program_iterator_next(&it);
        }
    }

    if ((ret = sm5_expand_signature(&program->input_signature)) < 0
            || (ret = sm5_expand_signature(&program->output_signature)) < 0
            || (ret = sm5_expand_signature(&program->patch_constant_signature)) < 0)
        goto done;
    if ((ret = sm5_merge_icbs(program, ctx)) < 0
            || (ret = sm5_hoist_indexable_temps(program)) < 0
            || (ret = sm5_initialise_indexable_temps(program)) < 0)
        goto done;

    program->normalisation_level = VSIR_NORMALISED_SM4;
    program->shader_version.major = 5;
    program->shader_version.minor = 0;
    /* The 5.0 global flags that apply to the translated program. */
    program->global_flags &= VKD3DSGF_REFACTORING_ALLOWED | VKD3DSGF_FORCE_EARLY_DEPTH_STENCIL
            | VKD3DSGF_ENABLE_RAW_AND_STRUCTURED_BUFFERS | VKD3DSGF_SKIP_OPTIMIZATION
            | VKD3DSGF_ENABLE_STENCIL_REF;

done:
    sm5_free_segments(segments, segment_count);
    vkd3d_free(builtins.instructions);
    vkd3d_free(dcls.instructions);
    return ret;
}

/* An unbounded descriptor range that the program indexes only with constants ends at the highest register
 * it uses. A range indexed dynamically stays unbounded: vsir_program_remap_descriptors_for_sm5() gives it
 * the descriptors of its binding. */
static enum vkd3d_result sm5_bound_descriptor_ranges(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions), use_it;
    struct vkd3d_shader_instruction *ins, *use;
    struct vsir_register_range *range;
    struct vsir_operand *dcl_reg;
    unsigned int i, last;
    bool dynamic;

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        if (!(range = sm5_remap_declaration(ins, &dcl_reg)) || range->last != ~0u)
            continue;

        last = range->first;
        dynamic = false;
        use_it = vsir_program_iterator(&program->instructions);
        for (use = vsir_program_iterator_head(&use_it); use; use = vsir_program_iterator_next(&use_it))
        {
            for (i = 0; i < use->src_count + use->dst_count; ++i)
            {
                const struct vsir_operand *reg = i < use->src_count
                        ? &use->src[i].reg : &use->dst[i - use->src_count].reg;

                if (reg->type == dcl_reg->type && reg->idx_count >= 2
                        && reg->idx[0].offset == dcl_reg->idx[0].offset)
                {
                    last = max(last, reg->idx[1].offset);
                    dynamic |= !!reg->idx[1].rel_addr;
                }
            }
        }
        if (dynamic)
            continue;
        range->last = last;
        if (dcl_reg->idx_count >= 3)
            dcl_reg->idx[2].offset = last;
    }

    return VKD3D_OK;
}

/* An instruction that indexes a descriptor array dynamically is repeated once per element by
 * vsir_program_remap_descriptors_for_sm5(); its SSA results go through temps, which may be written by
 * each copy: "op temp, ..., t[index]; mov ssa, temp". */
static enum vkd3d_result sm5_isolate_indexed_descriptor_results(struct vsir_program *program,
        struct vsir_transformation_context *ctx)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    struct vkd3d_shader_instruction *ins, *mov;
    unsigned int i, temp;
    bool indexed;

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        if (vsir_instruction_is_dcl(ins))
            continue;
        for (i = 0, indexed = false; i < ins->dst_count + ins->src_count && !indexed; ++i)
        {
            const struct vsir_operand *reg = i < ins->dst_count ? &ins->dst[i].reg : &ins->src[i - ins->dst_count].reg;

            indexed = sm5_remap_descriptor_type(reg->type) != VKD3D_SHADER_DESCRIPTOR_TYPE_FORCE_32BIT
                    && reg->idx_count >= 2 && reg->idx[1].rel_addr;
        }
        if (!indexed)
            continue;

        for (i = 0; i < ins->dst_count; ++i)
        {
            struct vsir_dst_operand dst = ins->dst[i];

            if (dst.reg.type != VSIR_REGISTER_SSA)
                continue;

            temp = program->temp_count++;
            ins->dst[i].reg.type = VSIR_REGISTER_TEMP;
            ins->dst[i].reg.idx[0].offset = temp;

            if (!vsir_program_iterator_insert_after(&it, 1))
                return VKD3D_ERROR_OUT_OF_MEMORY;
            ins = vsir_program_iterator_current(&it);
            mov = vsir_program_iterator_next(&it);
            if (!vsir_instruction_init_with_params(program, mov, &ins->location, VSIR_OP_MOV, 1, 1))
                return VKD3D_ERROR_OUT_OF_MEMORY;
            mov->dst[0] = dst;
            vsir_src_operand_init(&mov->src[0], VSIR_REGISTER_TEMP, dst.reg.data_type, 1);
            mov->src[0].reg.idx[0].offset = temp;
            mov->src[0].reg.dimension = dst.reg.dimension;
            mov->src[0].swizzle = VKD3D_SHADER_NO_SWIZZLE;
            if (dst.reg.dimension != VSIR_DIMENSION_VEC4)
                mov->src[0].swizzle = VKD3D_SHADER_SWIZZLE(X, X, X, X);
            /* Back to the instruction, for its next destination. */
            ins = vsir_program_iterator_prev(&it);
        }
    }

    return VKD3D_OK;
}

static void sm5_number_vector_reads(struct vsir_operand *reg, const unsigned int *numbers, unsigned int count)
{
    for (unsigned int i = 0; i < reg->idx_count; ++i)
    {
        if (reg->idx[i].rel_addr)
            sm5_number_vector_reads(&reg->idx[i].rel_addr->reg, numbers, count);
    }
    if (reg->type == VSIR_REGISTER_TEMP && reg->idx[0].offset < count)
        reg->idx[0].offset = numbers[reg->idx[0].offset];
}

/* The temporaries of a program as the DXIL parser makes it hold vectors that it puts together for single
 * instructions, from the first component on; it uses the same few for all of them. Each vector gets a
 * temporary of its own, which vsir_program_join_vectors() can follow. */
static enum vkd3d_result sm5_number_vectors(struct vsir_program *program, struct vsir_transformation_context *ctx)
{
    struct vsir_program_iterator it = vsir_program_iterator(&program->instructions);
    const unsigned int old_count = program->temp_count;
    unsigned int count, *numbers, i, j;
    struct vkd3d_shader_instruction *ins;

    if (!old_count)
        return VKD3D_OK;
    if (!(numbers = vkd3d_calloc(old_count, sizeof(*numbers))))
        return VKD3D_ERROR_OUT_OF_MEMORY;
    for (count = 0; count < old_count; ++count)
        numbers[count] = count;

    for (ins = vsir_program_iterator_head(&it); ins; ins = vsir_program_iterator_next(&it))
    {
        for (i = 0; i < ins->src_count; ++i)
            sm5_number_vector_reads(&ins->src[i].reg, numbers, old_count);
        for (i = 0; i < ins->dst_count; ++i)
        {
            struct vsir_operand *reg = &ins->dst[i].reg;

            for (j = 0; j < reg->idx_count; ++j)
            {
                if (reg->idx[j].rel_addr)
                    sm5_number_vector_reads(&reg->idx[j].rel_addr->reg, numbers, old_count);
            }
            if (reg->type != VSIR_REGISTER_TEMP || reg->idx[0].offset >= old_count)
                continue;
            if (ins->dst[i].write_mask & VKD3DSP_WRITEMASK_0)
                numbers[reg->idx[0].offset] = count++;
            reg->idx[0].offset = numbers[reg->idx[0].offset];
        }
    }
    program->temp_count = count;

    vkd3d_free(numbers);
    return VKD3D_OK;
}

enum vkd3d_result vsir_program_lower_sm6_for_sm5(struct vsir_program *program, uint64_t config_flags,
        const struct vkd3d_shader_compile_info *compile_info, struct vkd3d_shader_message_context *message_context)
{
    struct vsir_transformation_context ctx;

    VKD3D_ASSERT(program->normalisation_level == VSIR_NORMALISED_SM6);
    VKD3D_ASSERT(program->cf_type == VSIR_CF_BLOCKS);

    vsir_transformation_context_init(&ctx, program, config_flags, compile_info, message_context);
    vsir_transform(&ctx, sm5_number_vectors);
    vsir_transform(&ctx, sm5_lower_u64_switches);
    vsir_transform(&ctx, sm5_check_features);
    vsir_transform(&ctx, sm5_lower_instructions);
    vsir_transform(&ctx, sm5_lower_whole_powers);
    vsir_transform(&ctx, sm5_narrow_buffer_loads);
    vsir_transform(&ctx, vsir_program_materialise_phi_ssas_to_temps);
    vsir_transform(&ctx, vsir_program_lower_switch_to_selection_ladder);
    vsir_transform(&ctx, vsir_program_structurize);
    vsir_transform(&ctx, sm5_lower_io_and_operands);
    vsir_transform(&ctx, sm5_bound_descriptor_ranges);
    vsir_transform(&ctx, sm5_isolate_indexed_descriptor_results);

    if (TRACE_ON() && ctx.result >= 0)
        vsir_program_trace(program);

    return ctx.result;
}
