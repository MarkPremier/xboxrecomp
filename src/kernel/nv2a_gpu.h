#ifndef NV2A_GPU_H
#define NV2A_GPU_H

#include <stdint.h>
#include "../d3d/nv2a_shader_cpu.h"

#ifdef __cplusplus
extern "C" {
#endif

int nv2a_gpu_available(void);
/* The graphics device was lost (the driver stopped answering and was reset, or
 * was updated): nothing more can be drawn. `handler` is told once, with why,
 * on the thread that draws, and is expected to tell the player and end the
 * program. nv2a_gpu_check_lost: whether it is, telling the handler; called at
 * each flip and where a failed draw would end the program. */
void nv2a_gpu_set_lost_handler(void (*handler)(const char *why));
int nv2a_gpu_check_lost(void);
int nv2a_gpu_compile(void);
/* Current native presentation interval, including live window changes. */
int xbox_GetPresentInterval(void);
/* Recent flips show a full-screen video (a textured-quad movie or PVIDEO). */
int xbox_VideoActive(void);
/* Live fixed flip limit: 0 unlimited, -2 emulated vblank, 1..1000 Hz.
 * Reads RECOMP_FPS_CAP until explicitly set; movie pacing remains separate. */
void xbox_SetFrameLimit(int hz);
int xbox_GetFrameLimit(void);
void nv2a_gpu_sync(void);
void nv2a_gpu_wait(void);
void nv2a_gpu_flush(void);
uint32_t nv2a_gpu_flip(const void *presented, size_t bytes, uint32_t va, uint32_t pitch);
/* Show a flip in a window through a swap chain: the surface at `presented`
 * straight from its texture (no publish), or CPU pixels (0x00RRGGBB rows).
 * Both letterbox to aspect_w:aspect_h and return 0 when they could not, so the
 * caller falls back to the guest-RAM route. */
int nv2a_gpu_present_surface(void *window, const void *presented, uint32_t pitch, uint32_t rows,
                             uint32_t aspect_w, uint32_t aspect_h, int interval);
int nv2a_gpu_present_pixels(void *window, const uint32_t *pixels, uint32_t width, uint32_t height,
                            int interval);
/* The shape of the last frame shown, width over height, letterboxed in the
 * window's client area (0 before the first). */
float nv2a_gpu_presented_aspect(void);
/* Render at `scale` times the title's size (1 to 8; 0 matches the monitor, as
 * RECOMP_RENDER_SCALE=auto) from the next flip on. Any thread. */
void nv2a_gpu_set_render_scale(float scale);
/* Widescreen: the screen's targets `factor` times as wide as 4:3 (4/3 for
 * 16:9, 1 for off), 3D draws widened through the title's projection
 * registers (most specific first; D3D's c0, c[96], by default) and 2D draws
 * kept at 4:3. From the next flip; any thread. */
void nv2a_gpu_set_wide_factor(float factor);
/* The title widens its own field of view (and culling) by the wide factor:
 * 3D draws then keep their projection and are only stretched; 2D draws are
 * still squeezed back to 4:3. Off by default. Any thread. */
void nv2a_gpu_set_wide_title_fov(int on);
/* For a title's own menus on a wide screen, with the title's view as above:
 * the 2D picture is moved to the middle 4:3 as a whole, whatever reaches its
 * edges too, so that the title can draw beyond them (x from 320 - 320 * factor
 * to 320 + 320 * factor); 3D drawn into a part of the screen moves with it.
 * What spans the screen from edge to edge still fills it. From the next flip,
 * off by default. Any thread. */
void nv2a_gpu_set_wide_layout(int on);
/* Consecutive flips with no 3D draw on the screen (2D-only screens). */
int nv2a_gpu_frames_without_3d(void);
void nv2a_gpu_set_projection_registers(const int *registers, int count);
/* Draw `bgra` (width x height, B8G8R8A8) wherever the title binds a texture
 * whose bytes in guest memory hash (FNV-1a 64) to `hash`. Before the title
 * starts drawing. RECOMP_TEXTURE_DUMP=<dir> writes textures with their hashes. */
void nv2a_gpu_replace_texture(uint64_t hash, const uint32_t *bgra, uint32_t width, uint32_t height);
/* Replacements drawn (the default) or not, from the next flip; any thread. */
void nv2a_gpu_set_texture_replacements(int on);
/* Image files (PNG or DDS, texture_image.h) drawn for the title's textures: the
 * texture whose bytes hash to hashes[i] as the file paths[i]. The list takes
 * the place of the one before (count 0: none), from the next flip; any thread.
 * A file is read in the background when its texture is first drawn or made
 * ahead, and the title's own is drawn until then. */
void nv2a_gpu_set_texture_files(const uint64_t *hashes, const char *const *paths, uint32_t count);
/* How many of them are being read now. */
uint32_t nv2a_gpu_texture_files_loading(void);
/* The hash all of these go by. */
uint64_t nv2a_gpu_texture_hash(const void *bytes, size_t size);

/* As nv2a_gpu_replace_texture, but any time and on its own (not switched by
 * nv2a_gpu_set_texture_replacements): `levels` mip levels, each after the one
 * before and half its size (at least 1x1); a null `bgra` draws the title's
 * own image again. From the next flip; any thread. */
void nv2a_gpu_set_texture_override(uint64_t hash, const uint32_t *bgra, uint32_t width, uint32_t height,
                                   uint32_t levels);
/* DIAG (RECOMP_DRAW_LOG): -1 unless a frame's draws are being logged, else the next draw's number. */
int nv2a_gpu_draw_log_next(void);
/* A title's marker in the push buffer (method 0x1FC on subchannel 0), in its
 * place among the draws: 0x5EE00001/2 its see-through world starts/ends
 * (0x5EE00005 more of it starts, added to what was recorded; between them
 * 0x5EE00006 only its water is drawn, 0x5EE00007 only the rest),
 * 0x5EE00003/4 the particles drawn after it (see_through, nv2a_gpu.cpp),
 * 0x5EE00008 its solid world is drawn (ambient occlusion goes here). */
void nv2a_gpu_host_marker(uint32_t value);
/* DIAG (RECOMP_DRAW_LOG): log the draws of the frame after the next flip. */
void nv2a_gpu_draw_log_ask(void);
/* Anisotropic filtering for mipmapped textures, 1 (the title's) to 16; MSAA
 * samples for the screen's targets, 1 (off) to 8, from the next flip. Any thread. */
void nv2a_gpu_set_anisotropy(int level);
void nv2a_gpu_set_msaa(int samples);
/* Heat haze: 0 as the console draws it, 1 smooth (bump offsets filtered), 2
 * enhanced (full-resolution refraction, feathered edges and fade), 3 off.
 * From the next flip; any thread. */
void nv2a_gpu_set_heat_haze(int mode);
/* Antialiased alpha-test edges with MSAA (grass, leaves): 1 on, 0 off. Any
 * thread; the next draw sees it. */
void nv2a_gpu_set_alpha_coverage(int on);
/* Per-pixel lighting of vertex programs (nv2a_gpu.cpp): 0 per vertex,
 * as the console; 1 characters (programs that skin). Any thread; the next
 * draw sees it. RECOMP_PIXEL_LIGHTING overrides. */
void nv2a_gpu_set_pixel_lighting(int mode);
/* Temporal anti-aliasing of the 3D scene (nv2a_gpu.cpp): 0 off, 1 the
 * renderer's own, 2 NVIDIA DLSS as DLAA through dlss_bridge.dll beside the
 * program (the renderer's own when that cannot run). Any thread; from the
 * next frame. */
void nv2a_gpu_set_taa(int mode);
void nv2a_gpu_allow_dlaa(int allowed);
/* Ambient occlusion on the solid world (nv2a_gpu.cpp), for a title that marks
 * where that is drawn (0x5EE00008): 0 off, 1 subtle, 2 medium, 3 strong. Any
 * thread; the next frame sees it. RECOMP_AO overrides; the second says which
 * is on. */
void nv2a_gpu_set_ambient_occlusion(int level);
int nv2a_gpu_ambient_occlusion(void);
/* For a title that marks nothing but gives its layers a part of the depth
 * range each: the solid world is what ends, far away, from `low` to `high` of
 * it (0 to 1). 0, 0: by the marks. */
void nv2a_gpu_set_occlusion_layer(float low, float high);
/* How the title's water is drawn (nv2a_gpu.cpp): 0 as the title does, 1 the
 * same colours but clear in the shallows and soft at the shore, the sky on it,
 * 2 bending what is under it and mirroring what is around. Any thread; the
 * next frame sees it. RECOMP_WATER overrides. */
void nv2a_gpu_set_water(int style);
/* While a loading screen is up: the temporal targets and DLAA for a scene
 * `wide` times 4:3's width, made ahead of its first frame. Any thread. */
void nv2a_gpu_prepare_scene(float wide);
/* For so long, give the graphics card enough to do that it does not slow down
 * (a loading screen's end), or 0: no longer. Any thread. */
void nv2a_gpu_keep_awake(uint32_t milliseconds);
void nv2a_gpu_set_shadow_scale(int factor);
void nv2a_gpu_surface_modified(const void *addr, size_t bytes);
void nv2a_gpu_surface_publish(const void *addr, size_t bytes);
void nv2a_gpu_invalidate(void);
void nv2a_gpu_report(void);
/* NV097 occlusion counter. Counting survives enable/disable until reset;
 * result waits for the counted draws and returns logical guest pixels. */
void nv2a_gpu_zpass_reset(void);
void nv2a_gpu_zpass_enable(int enabled);
uint32_t nv2a_gpu_zpass_result(void);
/* Async reports retain their counter snapshot across resets. Poll from the
 * executor thread even when PUT stops; callbacks run there once data is ready. */
typedef void (*Nv2aGpuZpassCompletion)(void *context, uint32_t pixels);
void nv2a_gpu_zpass_queue_report(void *context, Nv2aGpuZpassCompletion complete);
/* As above for a report the title reissues every frame at the same place
 * (key, e.g. its destination): once the host GPU runs behind, it is answered
 * with that place's previous count instead of stalling the title. */
void nv2a_gpu_zpass_queue_report_keyed(void *context, Nv2aGpuZpassCompletion complete, uintptr_t key);
int nv2a_gpu_zpass_poll(void); /* nonzero while reports remain pending */
void nv2a_gpu_zpass_drain(void); /* ordering barrier before GPU memory releases */

#define NV2A_GPU_MAX_VERTICES 65536u
#define NV2A_GPU_MAX_INDICES 196608u
#define NV2A_GPU_TOPOLOGY_TRIANGLES 0u
#define NV2A_GPU_TOPOLOGY_LINES 1u
#define NV2A_GPU_TOPOLOGY_POINTS 2u

typedef struct Nv2aGpuVertex {
	float position[4], diffuse[4], specular[4], texture[4][4];
	float fog_coordinate;
	float normal[4];
	float weights[4];
	float attributes[16][4];
} Nv2aGpuVertex;

typedef struct Nv2aGpuTexture {
	const uint8_t *source;
	uint32_t source_bytes, width, height, pitch, format, linear, address_u, address_v;
	uint32_t cube, face_stride;
	uint32_t depth;
	uint32_t address_w, filter, control0, control0_valid, border_color;
	uint32_t color_key;
	uint32_t mip_levels;
	uint32_t disabled; /* sampled by the stage program but the texture unit is off */
	uint32_t shadow;      /* depth texture under a 3D-projective stage: shadow compare */
	uint32_t shadow_func; /* SET_SHADOW_DEPTH_FUNC, 0 NEVER .. 7 ALWAYS */
	float bump_matrix[4], bump_scale, bump_offset;
	void *decode_context;
	int (*decode)(void *, uint32_t, uint32_t, uint32_t *);
	int (*decode_face)(void *, uint32_t, uint32_t, uint32_t, uint32_t *);
	int (*decode_level)(void *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t *);
	int (*decode_volume)(void *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t *);
} Nv2aGpuTexture;

static inline int nv2a_gpu_texture_enabled(const Nv2aGpuTexture *binding)
{
	return !binding->control0_valid || (binding->control0 & (1u << 30)) != 0;
}

static inline int nv2a_gpu_texture_mode_samples(uint32_t mode)
{
	switch (mode) {
	case 1: case 2: case 3: case 6: case 7: case 9: case 11: case 12: case 14: case 15: case 16: case 18:
		return 1;
	default:
		return 0;
	}
}

typedef struct Nv2aGpuDraw {
	uint8_t *color, *depth;
	uint32_t width, height, pitch, bytes_per_pixel, depth_pitch, depth_format;
	uint32_t clip_x, clip_y, clip_width, clip_height;
	/* Unspecified window clipping preserves the direct-call surface-scissor contract. */
	uint32_t window_clip_valid, window_clip_type;
	uint32_t window_clip_horizontal[8], window_clip_vertical[8];
	uint32_t stage_program, alpha_enable, alpha_function, alpha_reference, control0;
	uint32_t shader_clip_mode, shader_other_stage_input;
	uint32_t shader_dot_mapping;
	float shader_eye_vector[3];
	uint32_t shader_eye_vector_valid;
	uint32_t fog_enable, fog_mode;
	float fog_parameters[3];
	uint32_t fog_gen_mode;
	float fog_plane[4];
	uint32_t depth_enable, depth_function, depth_mask;
	uint32_t zmin_max_control, depth_range_valid;
	float depth_clip_min, depth_clip_max;
	uint32_t stencil_enable, stencil_function, stencil_reference, stencil_read_mask, stencil_write_mask;
	uint32_t stencil_fail, stencil_depth_fail, stencil_pass;
	uint32_t cull_enable, cull_face, front_face, polygon_front, polygon_back;
	uint32_t polygon_offset_enable;
	float polygon_offset_scale, polygon_offset_bias;
	uint32_t blend_enable, blend_source, blend_destination, blend_equation, blend_constant, color_mask;
	Nv2aCpuCombiners combiners;
	Nv2aGpuTexture textures[4];
	const uint32_t (*vertex_program)[4];
	const uint32_t *vertex_valid;
	const float (*vertex_constants)[4];
	uint32_t vertex_start, fixed_transform, flat_shading;
	/* Vertex program: the attributes it reads (bit n = attribute n), the
	 * ones uploaded, packed in order. */
	uint32_t attribute_mask;
	const uint32_t *indices;
	uint32_t index_count;
	uint32_t topology, point_size;
	/* Fixed-function state; guest vertex programs do not consult it. */
	uint32_t lighting_enable, specular_enable, light_enable_mask, color_material, light_control;
	uint32_t normalization_enable, skin_mode, texgen_view_model;
	uint32_t texgen[4][4], texture_matrix_enable[4];
	float material_alpha, specular_power;
	float scene_ambient[4], material_emission[4];
	float light_ambient[8][4], light_diffuse[8][4], light_specular[8][4];
	float light_local_position[8][4];    /* xyz = position, w = range */
	float light_local_attenuation[8][4]; /* xyz = constant/linear/quadratic coefficients */
	float light_infinite_direction[8][4];
	float light_infinite_half_vector[8][4];
	float light_spot_direction[8][4];    /* xyz = direction, w = spot cone parameter */
	/* Anti-aliasing factor of the surface (SET_SURFACE_FORMAT bits 12-15):
	 * width/height/clip above are in real surface pixels, vertex positions
	 * in logical ones, so the shader divides by the logical size. 0 = 1. */
	uint32_t aa_scale_x, aa_scale_y;
	/* Nonzero: changes whenever a program word is loaded, so with the
	 * start it names the program's contents (what the draw path works out
	 * from the program is kept until it changes). 0: work it out each time. */
	uint64_t vertex_serial;
} Nv2aGpuDraw;

int nv2a_gpu_draw(const Nv2aGpuDraw *state, Nv2aGpuVertex *vertices, uint32_t count);
/* A texture made ahead of its first draw: 1 if it was not there yet. Executor
 * thread only. */
int nv2a_gpu_preload_texture(const Nv2aGpuTexture *binding);
/* For the hitch log: seconds the executor held frames to the limit, and waited
 * for the title. */
void nv2a_gpu_waited(double limit, double title);
/* Geometry cache for vertex-program batches (nv2a_gpu.cpp). find: 1 and
 * the kept copy's vertex/index counts if `key` is kept. hint: for the next
 * nv2a_gpu_draw only -- mode 1 draws the kept copy (vertices unread), mode 2
 * keeps this draw's under `key`. Executor thread only. */
int nv2a_gpu_geometry_find(uint64_t key, uint32_t *count, uint32_t *index_count);
void nv2a_gpu_geometry_hint(uint64_t key, int mode);
void nv2a_gpu_geometry_stats(uint64_t *hits, uint64_t *stores, uint64_t *entries, uint64_t *bytes);
/* During nv2a_gpu_draw: 1 if the batch being drawn reaches both the left and
 * the right edge of a screen `width` logical pixels wide (nv2a_pb_exec.c). */
int nv2a_pb_exec_batch_spans(float width);
/* 1 = queued, 0 = use CPU clear, -1 = native resource failure. */
int nv2a_gpu_clear(const Nv2aGpuDraw *state, uint32_t flags, uint32_t color, uint32_t depth);
/* Shadows: 0 as the console, 1 enhanced (exact float depth, ending at the
 * level's surfaces; where those are not known, fading below indoor floors).
 * The level and mode can change independently. */
void nv2a_gpu_set_shadow_mode(int mode);
void nv2a_gpu_set_shadow_indoor(int indoor);
/* The level's own surfaces, a triangle list in the world (three floats a
 * vertex, copied): with enhanced shadows one stops at the first of them
 * beyond its caster. None: shadows go on through them, as on the console. */
void nv2a_gpu_set_shadow_level(const float *positions, uint32_t vertices);
int nv2a_gpu_shadow_level_wanted(void);
/* Pixel shaders to compile in the background at the first draw, besides those
 * this machine is known to use: for each its word count, then the words, as
 * in the <executable>.variants list. The memory stays the caller's and must
 * stay. Before the title starts drawing. RECOMP_SHADER_SEED=0: not used. */
void nv2a_gpu_set_shader_seed(const uint32_t *pixel_shaders, uint32_t words);
int nv2a_gpu_execute_state(const uint32_t program[136][4], const uint32_t valid[136], uint32_t start,
						  const float attributes[16][4], float constants[192][4]);

#ifdef __cplusplus
}
#endif

#endif
