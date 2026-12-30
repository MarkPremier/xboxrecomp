/*
 * The state a batch is drawn with, and the batch itself.
 *
 * One structure, two ways to fill it: the pushbuffer decoder (nv2a_pb_exec.c)
 * for a title that writes the graphics chip's commands, and the host queue
 * (gpu_queue.h) for one whose graphics library is native code and that never
 * writes any. What draws from it is the same for both.
 */
#ifndef XBOXRECOMP_GPU_STATE_H
#define XBOXRECOMP_GPU_STATE_H

#include <stdint.h>
#include "../d3d/nv2a_shader_cpu.h"

/* One immediate vertex, as this file packs it for the shared draw path:
 * position float4, diffuse D3DCOLOR, texcoord0 float2. */
#define IMM_VERTEX_DWORDS 7

/* One vertex attribute stream, as the title describes it. Attribute 0 is
 * position; the rest are colours, texture coordinates and so on. */
typedef struct VertexAttr {
    uint32_t offset;      /* guest address of element 0 */
    uint32_t type;        /* NV097 data type nibble */
    uint32_t size;        /* components per element */
    uint32_t stride;      /* bytes between elements */
} VertexAttr;

#define NV_VERTEX_ATTRS 16
#define NV_VERTEX_CACHE_SIZE 4096
/* Dwords of INLINE_ARRAY per batch. The NV2A has no such limit: at 4096 a
 * batch of particle quads stopped at 682 vertices and the rest were dropped
 * unseen -- Turok's blood splats, which Keep decals lets pile up, vanished
 * by where the camera looked. 1 MB holds 43690 such vertices, within the
 * backend's NV2A_GPU_MAX_VERTICES. */
#define NV_MAX_INLINE   (1u << 18)
#define NV_MAX_IMMEDIATE 4096          /* dwords of immediate-mode vertices per batch */

/* Texture stage 0, decoded from what the title programmed.
 *
 * Only stage 0: it is the only one the dashboard configures, and a stage
 * nothing writes to is a stage nothing can be sampled from. The rest arrive
 * as unhandled methods and are counted as such, which is how the next title
 * that needs them will say so. */
typedef struct {
    uint32_t offset;                    /* resolved guest address of texel (0,0) */
    uint32_t raw_offset;                /* address as written by the pushbuffer */
    uint32_t width, height;             /* from IMAGE_RECT               */
    uint32_t pitch;                     /* bytes per row, from CONTROL1  */
    uint32_t color;                     /* NV097 colour-format code      */
    uint32_t raw_format;
    uint32_t addr_u, addr_v;            /* wrap mode per axis            */
    uint32_t addr_w, filter, control0, control0_valid, border_color;
    uint32_t color_key;
    float bump_matrix[4], bump_scale, bump_offset;
    int      valid;
} Texture;

typedef struct GpuState {
    VertexAttr attr[NV_VERTEX_ATTRS];
    float uniform_attr[NV_VERTEX_ATTRS][4];
    uint32_t uniform_valid;
    uint32_t   prim;                    /* SET_BEGIN_END parameter, 0 = ended */
    uint32_t   *idx;
    uint32_t   idx_count, idx_capacity, max_index_count;
    uint32_t   batch_array32_count;
    uint64_t   array16_indices, array32_indices, draw_array_indices, wide_indices;
    uint64_t   native_array32_batches;
    /* INLINE_ARRAY payload: vertices written straight into the pushbuffer
     * instead of into a buffer the title points at. Same vertex format, a
     * different place to read them from. */
    uint32_t   inline_buf[NV_MAX_INLINE];
    uint32_t   inline_count;
    /* Current values of the immediate-mode attributes, and how many complete
     * vertices they have produced in this batch. */
    float      imm_pos[4];
    uint32_t   imm_diffuse;
    float      imm_tex[2];
    uint32_t   imm_count;
    float      imm_attributes[NV_MAX_IMMEDIATE / IMM_VERTEX_DWORDS][NV_VERTEX_ATTRS][4];
    int        immediate_active;
    int        inline_active;
    uint32_t   draws, verts, nonzero_draws;
    float      min_x, max_x, min_y, max_y;
    uint32_t color_offset, color_base, pitch, format;
    /* The surface the last batch actually drew into. A double-buffered title
     * has already pointed color_offset at the next buffer and cleared it by
     * the time the flip arrives, so dumping the current one dumps the frame
     * that has not been drawn yet -- which is how a correctly rendered
     * sequence came out as 12 black BMPs. */
    uint32_t drawn_offset;
    /* The pitch and height of that surface when it was drawn. By the flip the
     * title has usually set up the next frame's surface, and its pitch is not
     * this one's: Turok draws its 1280x480 scene, resolves it into the
     * 640x480 display buffer, then rebinds the scene surface before
     * FLIP_STALL. Presenting the display buffer at the scene's 5120-byte
     * pitch showed its top half doubled with alternate rows garbled. */
    uint32_t drawn_pitch, drawn_height;
    /* A full-screen movie drawn as a textured quad: this frame's, the last's. */
    uint32_t frame_has_draw, frame_has_video, video_active;
    uint64_t pixels;
    uint32_t pixel_max;   /* brightest value any pixel write carried */
    uint32_t clip_x, clip_w, clip_y, clip_h;
    uint32_t window_clip_valid, window_clip_type;
    uint32_t window_clip_horizontal[8], window_clip_vertical[8];
    uint32_t clear_color;
    /* Clear rectangle (SET_CLEAR_RECT_*): the part of the surface clip that
     * CLEAR_SURFACE touches. As on the chip these are inclusive edges: _w is
     * the last column and _h the last row, not a width and a height. Used
     * only where clear_rect_valid says so (1 across, 2 down), so a title that
     * leaves it alone clears its whole clip. Serious Sam fills its menus'
     * sliders with it. */
    uint32_t clear_rect_x, clear_rect_w, clear_rect_y, clear_rect_h;
    uint32_t clear_rect_valid;
    /* Benign render state captured so it is classified rather than counted.
     * The software rasteriser does not act on any of it. */
    uint32_t anti_alias_control, swath_width, stipple_enable, occlude_zstencil_en;
    uint32_t point_params_enable, point_smooth_enable, dither_enable;
    uint32_t transform_cxt_write_en;
    uint32_t clears, unhandled_total;
    /* A flush is a full GPU->CPU readback, so which guest event drives it says
     * where to make it cheaper. See nv2a_pb_exec_report. */
    uint32_t flush_flip, flush_semaphore, flush_wait_idle, flush_fence,
             flush_clear, flush_raster, flush_report, flush_present;
    uint32_t semaphore_context, semaphore_offset;
    uint32_t report_context;
    uint64_t report_timestamp;
    uint32_t zpass_enabled;        /* counting visible pixels */
    uint64_t zpass_cpu_count;
    uint32_t flip_read, flip_write, flip_modulo, flips;
    uint32_t tris_drawn, tris_skipped_offscreen, batches_untransformed;
    /* Why a batch came out flat. "Untextured" has two causes that look
     * identical on screen and want opposite fixes: the batch carried no
     * texture coordinates, or it did and the stage was not usable. */
    uint32_t batches_textured, batches_no_uv, batches_no_tex;
    uint32_t blend_enable, blend_sfactor, blend_dfactor;
    uint32_t blend_equation, blend_constant, color_mask;
    uint32_t combiner_control, shader_stage_program, transform_execution_mode;
    uint32_t shader_clip_mode, shader_other_stage_input;
    uint32_t shader_dot_mapping;
    float shader_eye_vector[3];
    uint32_t shader_eye_vector_valid;
    uint32_t vp_program[136][4], vp_valid[136];
    float vp_constants[192][4], viewport_offset[4], viewport_scale[4];
    uint32_t vp_load, vp_start, constant_load, vp_words, constant_words;
    Nv2aCpuCombiners combiners;
    uint32_t shade_mode, alpha_enable, alpha_func, alpha_ref;
    uint32_t shadow_func;          /* SET_SHADOW_DEPTH_FUNC, for shadow-map stages */
    uint32_t depth_offset, depth_pitch, depth_clear, depth_enable, depth_func, depth_mask, control0;
    uint32_t zmin_max_control, depth_range_valid;
    float depth_clip_min, depth_clip_max;
    uint32_t fog_enable, fog_mode;
    float fog_parameters[3];
    uint32_t fog_gen_mode;
    float fog_plane[4];
    uint32_t stencil_enable, stencil_func, stencil_ref, stencil_read_mask, stencil_write_mask;
    uint32_t stencil_fail, stencil_depth_fail, stencil_pass;
    uint32_t cull_enable, cull_face, front_face, polygon_front, polygon_back, point_size;
    uint32_t polygon_offset_enable;
    float polygon_offset_scale, polygon_offset_bias;
    uint32_t depth_rejected, depth_written;
    /* Fixed-function lighting. Only consulted when transform_execution_mode
     * selects the fixed-function transform (not a vertex program); vertex
     * programs light via microcode instead. */
    uint32_t lighting_enable, specular_enable, light_enable_mask, color_material, light_control;
    uint32_t normalization_enable, skin_mode, texgen_view_model;
    uint32_t texgen[4][4], texture_matrix_enable[4];
    float material_alpha, specular_power;
    float specular_params[6];
    float scene_ambient[4], material_emission[4];
    float light_ambient[8][4], light_diffuse[8][4], light_specular[8][4];
    float light_local_position[8][4];    /* xyz = position, w = range */
    float light_local_attenuation[8][4]; /* xyz = constant/linear/quadratic coefficients */
    float light_infinite_direction[8][4];
    float light_infinite_half_vector[8][4];
    float light_spot_direction[8][4];    /* xyz = direction, w = spot cone parameter */
    uint32_t shader_vertices, shader_failures, shader_pixels;
    uint32_t composite_valid;
    float transform_data[4];
    uint32_t state_shader_runs, state_shader_failures;
    double raster_seconds;
    uint64_t gpu_attribute_fetches, gpu_attribute_skips, gpu_zero_bytes_saved;
    uint64_t gpu_memset_bytes, gpu_unique_vertices;
    double gpu_prepare_seconds, gpu_submit_seconds;
    uint32_t gpu_batches, cpu_batches;
    int combiners_configured;
    Texture extra_tex[3];
    Texture  tex;
} GpuState;

#endif
