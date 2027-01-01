/*
 * The render thread's half of the graphics queue (gpu_queue.h), part of
 * nv2a_pb_exec.c: it draws with that file's batch builder and surface code.
 */

/* One batch as the queue describes it. */
typedef struct QueueBatch {
    uint32_t prim;
    uint32_t *idx;
    uint32_t count, capacity;
    const uint32_t *vertices;           /* its own vertices, or NULL: from the arrays */
    uint32_t dwords;
} QueueBatch;
static QueueBatch s_batch;

/* A ready-made list being gone through: one draw at a time. */
static struct { uint32_t at, end; } s_list;

static uint32_t *batch_room(uint32_t more)
{
    uint64_t need = (uint64_t)s_batch.count + more;
    if (need > s_batch.capacity) {
        uint32_t capacity = s_batch.capacity ? s_batch.capacity : 65536u;
        uint32_t *grown;
        while (capacity < need) capacity *= 2u;
        grown = (uint32_t *)realloc(s_batch.idx, (size_t)capacity * sizeof *grown);
        if (!grown) {
            fprintf(stderr, "[GPU] no memory for %u indices\n", capacity);
            fflush(stderr);
            _Exit(EXIT_FAILURE);
        }
        s_batch.idx = grown;
        s_batch.capacity = capacity;
    }
    return s_batch.idx + s_batch.count;
}

static void batch_range(uint32_t first, uint32_t count)
{
    uint32_t *out = batch_room(count), i;
    for (i = 0; i < count; i++) out[i] = first + i;
    s_batch.count += count;
}

static void batch_indices(const uint16_t *indices, uint32_t count)
{
    uint32_t *out = batch_room(count), i = 0;
    const __m128i zero = _mm_setzero_si128();
    for (; i + 8 <= count; i += 8) {
        __m128i v = _mm_loadu_si128((const __m128i *)(indices + i));
        _mm_storeu_si128((__m128i *)(out + i), _mm_unpacklo_epi16(v, zero));
        _mm_storeu_si128((__m128i *)(out + i + 4), _mm_unpackhi_epi16(v, zero));
    }
    for (; i < count; i++) out[i] = indices[i];
    s_batch.count += count;
}

/* The models' draw lists come ready made on the title's disc, in the form
 * its own library stored them: packets of a header (how many words, which
 * kind) and the words. Only draws are in them. 1: s_batch is the next one. */
static int list_next(void)
{
    const uint8_t *memory = (const uint8_t *)xbox_GetMemoryOffset();
    s_batch.prim = 0;
    s_batch.count = 0;
    s_batch.vertices = NULL;
    while (s_list.at < s_list.end) {
        uint32_t head = *(const uint32_t *)(memory + s_list.at);
        uint32_t words = (head >> 18) & 0x7FFu, kind = head & 0x1FFCu, i;
        const uint32_t *data = (const uint32_t *)(memory + s_list.at + 4u);
        if ((head & 0xA0030003u) || s_list.at + 4u + words * 4u > s_list.end) {
            static unsigned said;
            if (said++ < 8)
                fprintf(stderr, "[GPU] draw list: %08X at %08X is not one of its packets\n", head, s_list.at);
            break;
        }
        s_list.at += 4u + words * 4u;
        switch (kind) {
        case NV097_SET_BEGIN_END:
            if (!words) break;
            if (data[0]) { s_batch.prim = data[0]; s_batch.count = 0; }
            else if (s_batch.prim) return 1;
            break;
        case NV097_ARRAY_ELEMENT16: batch_indices((const uint16_t *)data, words * 2u); break;
        case NV097_ARRAY_ELEMENT32: memcpy(batch_room(words), data, words * 4u); s_batch.count += words; break;
        case NV097_DRAW_ARRAYS:
            for (i = 0; i < words; i++) batch_range(data[i] & 0xFFFFFFu, (data[i] >> 24) + 1u);
            break;
        case 0x0100: case 0x1710: break;                       /* padding */
        default: {
            static unsigned said;
            if (said++ < 16)
                fprintf(stderr, "[GPU] draw list: packet %04X (%u words, first %08X) at %08X is not a draw\n",
                        kind, words, words ? data[0] : 0u, s_list.at - 4u - words * 4u);
            break;
        }
        }
    }
    s_list.at = s_list.end = 0;
    return 0;
}

/* What a record does to the state; 0 for one that is an event of its own. */
static int queue_state(GpuState *state, const GpuRecord *record)
{
    const uint32_t *data = record->data;
    switch (record->op) {
    case GPU_OP_PUT:
        memcpy((uint8_t *)state + data[0], data + 1, record->bytes - sizeof *record - 4u);
        return 1;
    case GPU_OP_PROGRAM: {
        uint32_t i;
        memcpy(state->vp_program[data[0]], data + 2, data[1] * 16u);
        for (i = 0; i < data[1]; i++) state->vp_valid[data[0] + i] = 15u;
        state->vp_words += data[1] * 4u;
        return 1;
    }
    case GPU_OP_FENCE: gpu_queue_reached(data[0]); return 1;
    default: return 0;
    }
}

/* s_batch from a draw's record. */
static void queue_batch(const GpuRecord *record)
{
    const uint32_t *data = record->data;
    s_batch.prim = data[0];
    s_batch.count = 0;
    s_batch.vertices = NULL;
    if (record->op == GPU_OP_DRAW) batch_range(data[1], data[2]);
    else if (record->op == GPU_OP_DRAW_INDEXED) batch_indices((const uint16_t *)(data + 2), data[1]);
    else { s_batch.vertices = data + 2; s_batch.dwords = data[1]; }
}

/* Draw s_batch with s_gpu's state. */
static void queue_draw(void)
{
    s_gpu.prim = s_batch.prim;
    s_gpu.batch_array32_count = 0;
    s_gpu.imm_count = 0;
    s_gpu.idx_count = 0;
    if (s_batch.vertices) {
        s_gpu.inline_count = s_batch.dwords < NV_MAX_INLINE ? s_batch.dwords : NV_MAX_INLINE;
        memcpy(s_gpu.inline_buf, s_batch.vertices, (size_t)s_gpu.inline_count * 4u);
        draw_inline_array();
        s_gpu.inline_count = 0;
    } else {
        uint32_t *own = s_gpu.idx, own_capacity = s_gpu.idx_capacity;
        s_gpu.inline_count = 0;
        s_gpu.idx = s_batch.idx;
        s_gpu.idx_count = s_batch.count;
        s_gpu.idx_capacity = s_batch.capacity;
        draw_primitive();
        s_gpu.idx = own;
        s_gpu.idx_capacity = own_capacity;
        s_gpu.idx_count = 0;
    }
    s_gpu.prim = 0;
}

uint32_t xbox_GpuAddress(uint32_t physical) { return dma_resolve(physical); }

void gpu_queue_run(void)
{
    gpu_front_init();
    for (;;) {
        const GpuRecord *record = gpu_queue_next(0);
        if (!record) {
            LARGE_INTEGER start, end, frequency;
            QueryPerformanceCounter(&start);
            record = gpu_queue_next(1);
            QueryPerformanceCounter(&end);
            QueryPerformanceFrequency(&frequency);
#if defined(_WIN32) || defined(RECOMP_GPU_NATIVE)
            nv2a_gpu_waited(0, (double)(end.QuadPart - start.QuadPart) / (double)frequency.QuadPart);
#endif
        }
        if (!record) return;
        if (!queue_state(&s_gpu, record)) {
            const uint32_t *data = record->data;
            switch (record->op) {
            case GPU_OP_DRAW: case GPU_OP_DRAW_INDEXED: case GPU_OP_DRAW_INLINE:
                queue_batch(record);
                queue_draw();
                break;
            case GPU_OP_DRAW_LIST:
                s_list.at = data[0];
                s_list.end = data[0] + data[1];
                while (list_next()) queue_draw();
                break;
            case GPU_OP_CLEAR:   clear_surface(data[0]); break;
            case GPU_OP_MARKER:  nv2a_gpu_host_marker(data[0]); break;
            case GPU_OP_COPY:    surface_copy(data[0], data[1], data[2], data[3], data[4], data[5]); break;
            case GPU_OP_PRESENT: present_frame(); break;
#if defined(_WIN32) || defined(RECOMP_GPU_NATIVE)
            case GPU_OP_SETTLE:
                if (data[0]) nv2a_gpu_memory_replaced();
                else nv2a_gpu_sync();
                break;
#endif
            default: break;
            }
        }
        gpu_queue_took(record);
    }
}

/* The state the title has set (state_save.h), while the render thread waits
 * (xbox_GpuSettle). */
void xbox_GpuStateVisit(XboxState *state)
{
    uint32_t *idx = s_gpu.idx, capacity = s_gpu.idx_capacity;
    uint32_t programs = s_gpu.vp_words, constants = s_gpu.constant_words;
    if (!xbox_StateBlock(state, "graphics", (uint32_t)sizeof s_gpu)) {
        xbox_StateRefuse(state, "it was made by another version");
        return;
    }
    xbox_StateBytes(state, &s_gpu, sizeof s_gpu);
    s_gpu.idx = idx;
    s_gpu.idx_capacity = capacity;
    if (state->pass == XBOX_STATE_LOAD) {
        /* What was made from a program is kept by its number: past both. */
        s_gpu.vp_words = (programs > s_gpu.vp_words ? programs : s_gpu.vp_words) + 4u;
        s_gpu.constant_words = (constants > s_gpu.constant_words ? constants : s_gpu.constant_words) + 4u;
    }
}

/* ---- the comparison (GPU_QUEUE_COMPARE) ---- */

/* The state as the queue has it; s_gpu is what the chip's commands made. */
static GpuState *s_want;
static uint64_t s_compared, s_differing;

enum { FIELD_HEX, FIELD_FLOAT };
typedef struct { const char *name; size_t offset, bytes; int kind; } CompareField;
#define FH(f) { #f, offsetof(GpuState, f), sizeof ((GpuState *)0)->f, FIELD_HEX }
#define FF(f) { #f, offsetof(GpuState, f), sizeof ((GpuState *)0)->f, FIELD_FLOAT }

static const CompareField SURFACE_FIELDS[] = {
    FH(color_offset), FH(depth_offset), FH(pitch), FH(depth_pitch), FH(format), FH(control0),
    FH(clip_x), FH(clip_w), FH(clip_y), FH(clip_h),
};
static const CompareField CLEAR_FIELDS[] = {
    FH(clear_color), FH(depth_clear), FH(clear_rect_x), FH(clear_rect_w), FH(clear_rect_y), FH(clear_rect_h),
};
static const CompareField DRAW_FIELDS[] = {
    FH(window_clip_type), FH(window_clip_horizontal), FH(window_clip_vertical),
    FH(shader_stage_program), FH(shader_clip_mode), FH(shader_other_stage_input), FH(shader_dot_mapping),
    FF(shader_eye_vector), FH(combiners.control), FH(combiners.final_input),
    FF(combiners.fog_color), FH(transform_execution_mode), FH(vp_start),
    FH(shade_mode), FH(alpha_enable), FH(alpha_func), FH(alpha_ref), FH(shadow_func),
    FH(depth_enable), FH(depth_func), FH(depth_mask), FH(zmin_max_control),
    FF(depth_clip_min), FF(depth_clip_max), FH(fog_enable), FH(fog_mode), FF(fog_parameters),
    FH(fog_gen_mode), FF(fog_plane), FH(stencil_enable), FH(stencil_func), FH(stencil_ref),
    FH(stencil_read_mask), FH(stencil_write_mask), FH(stencil_fail), FH(stencil_depth_fail),
    FH(stencil_pass), FH(cull_enable), FH(cull_face), FH(front_face), FH(polygon_front),
    FH(polygon_back), FH(point_size), FH(polygon_offset_enable), FF(polygon_offset_scale),
    FF(polygon_offset_bias), FH(blend_enable), FH(blend_sfactor), FH(blend_dfactor),
    FH(blend_equation), FH(blend_constant), FH(color_mask),
};
static const CompareField FIXED_FIELDS[] = {
    FH(lighting_enable), FH(specular_enable), FH(light_enable_mask), FH(color_material), FH(light_control),
    FH(normalization_enable), FH(skin_mode), FH(texgen_view_model), FH(texgen), FH(texture_matrix_enable),
};
static const CompareField LIT_FIELDS[] = {
    FF(material_alpha), FF(specular_power), FF(scene_ambient), FF(material_emission),
};
#undef FH
#undef FF

/* The first few of each field, and which draw. */
static void compare_said(const char *what, uint32_t index, uint32_t chip, uint32_t queue, int kind)
{
    static struct { const char *what; uint32_t count; } seen[256];
    static uint32_t seen_count;
    uint32_t i;
    float a, b;
    for (i = 0; i < seen_count && seen[i].what != what; i++) {}
    if (i == seen_count) {
        if (seen_count == 256) return;
        seen[seen_count++].what = what;
    }
    if (seen[i].count++ >= 6 && (seen[i].count & (seen[i].count - 1u))) return;
    memcpy(&a, &chip, 4);
    memcpy(&b, &queue, 4);
    if (kind == FIELD_FLOAT)
        fprintf(stderr, "[GPU-COMPARE] event %llu frame %u: %s[%u] chip %.9g queue %.9g (%u)\n",
                (unsigned long long)s_compared, s_gpu.flips, what, index, a, b, seen[i].count);
    else
        fprintf(stderr, "[GPU-COMPARE] event %llu frame %u: %s[%u] chip %08X queue %08X (%u)\n",
                (unsigned long long)s_compared, s_gpu.flips, what, index, chip, queue, seen[i].count);
}

/* The same but for how the two sides rounded. */
static int compare_close(uint32_t a, uint32_t b)
{
    float x, y, size;
    memcpy(&x, &a, 4);
    memcpy(&y, &b, 4);
    size = fabsf(x) > fabsf(y) ? fabsf(x) : fabsf(y);
    return fabsf(x - y) <= size * 1e-4f + 1e-5f;
}

static int compare_words(const char *name, const void *chip, const void *queue, size_t bytes, int kind)
{
    const uint32_t *a = (const uint32_t *)chip, *b = (const uint32_t *)queue;
    uint32_t i;
    if (!memcmp(a, b, bytes)) return 0;
    for (i = 0; i < bytes / 4u; i++)
        if (a[i] != b[i] && !(kind == FIELD_FLOAT && compare_close(a[i], b[i]))) { compare_said(name, i, a[i], b[i], kind); return 1; }
    return 0;
}

static int compare_fields(const CompareField *fields, size_t count)
{
    size_t i;
    int wrong = 0;
    for (i = 0; i < count; i++)
        wrong |= compare_words(fields[i].name, (const uint8_t *)&s_gpu + fields[i].offset,
                               (const uint8_t *)s_want + fields[i].offset, fields[i].bytes, fields[i].kind);
    return wrong;
}
#define COMPARE(list) compare_fields(list, sizeof list / sizeof *list)

/* Run the queue up to its next event, which should be of the kind `op` (any
 * draw is GPU_OP_DRAW). 1: it is, and *out is its record, still in the queue
 * unless a list made it. */
static int compare_advance(uint32_t op, const GpuRecord **out)
{
    static unsigned missing, order;
    if (!s_want) {
        s_want = (GpuState *)calloc(1, sizeof *s_want);
        if (!s_want) { fprintf(stderr, "[GPU] no memory to compare\n"); _Exit(EXIT_FAILURE); }
        s_want->blend_equation = 0x8006; s_want->color_mask = 0x01010101u;
        s_want->cull_face = 0x405; s_want->front_face = 0x900;
        s_want->polygon_front = s_want->polygon_back = 0x1B02;
        s_want->point_size = 8; s_want->specular_power = 1.0f;
    }
    *out = NULL;
    for (;;) {
        const GpuRecord *record;
        uint32_t kind;
        if (s_list.end) {
            if (list_next()) { if (op == GPU_OP_DRAW) return 1; continue; }
        }
        record = gpu_queue_next(0);
        if (!record) {
            if (missing++ < 16)
                fprintf(stderr, "[GPU-COMPARE] event %llu frame %u: the queue has nothing for the chip's %s\n",
                        (unsigned long long)s_compared, s_gpu.flips,
                        op == GPU_OP_DRAW ? "draw" : op == GPU_OP_CLEAR ? "clear" : "present");
            return 0;
        }
        if (queue_state(s_want, record) || record->op == GPU_OP_MARKER || record->op == GPU_OP_COPY) {
            gpu_queue_took(record);
            continue;
        }
        if (record->op == GPU_OP_DRAW_LIST) {
            s_list.at = record->data[0];
            s_list.end = record->data[0] + record->data[1];
            gpu_queue_took(record);
            continue;
        }
        kind = record->op == GPU_OP_DRAW_INDEXED || record->op == GPU_OP_DRAW_INLINE ? GPU_OP_DRAW : record->op;
        if (kind == op) { *out = record; return 1; }
        if (order++ < 32)
            fprintf(stderr, "[GPU-COMPARE] event %llu frame %u: the chip has %u, the queue %u\n",
                    (unsigned long long)s_compared, s_gpu.flips, op, kind);
        gpu_queue_took(record);
    }
}

static void compare_finish(const GpuRecord *record, int wrong)
{
    if (record) gpu_queue_took(record);
    s_compared++;
    s_differing += wrong != 0;
    if ((s_compared & 0x3FFFu) == 0)
        fprintf(stderr, "[GPU-COMPARE] %llu events, %llu differing, frame %u\n",
                (unsigned long long)s_compared, (unsigned long long)s_differing, s_gpu.flips);
}

static void compare_draw(void)
{
    const GpuRecord *record;
    uint32_t i, stage, stages;
    int wrong = 0;
    if (!compare_advance(GPU_OP_DRAW, &record)) { compare_finish(NULL, 1); return; }
    if (record) queue_batch(record);
    if (s_batch.prim != s_gpu.prim) { compare_said("primitive", 0, s_gpu.prim, s_batch.prim, FIELD_HEX); wrong = 1; }
    if ((s_batch.vertices != NULL) != (s_gpu.inline_active != 0)) {
        compare_said("inline", 0, s_gpu.inline_active, s_batch.vertices != NULL, FIELD_HEX);
        wrong = 1;
    } else if (s_batch.vertices) {
        if (s_batch.dwords != s_gpu.inline_count) {
            compare_said("inline words", 0, s_gpu.inline_count, s_batch.dwords, FIELD_HEX);
            wrong = 1;
        } else wrong |= compare_words("inline data", s_gpu.inline_buf, s_batch.vertices, (size_t)s_batch.dwords * 4u, FIELD_HEX);
    } else if (s_batch.count != s_gpu.idx_count) {
        compare_said("index count", 0, s_gpu.idx_count, s_batch.count, FIELD_HEX);
        wrong = 1;
    } else wrong |= compare_words("indices", s_gpu.idx, s_batch.idx, (size_t)s_batch.count * 4u, FIELD_HEX);
    for (i = 0; i < NV_VERTEX_ATTRS; i++) {
        const VertexAttr *a = &s_gpu.attr[i], *b = &s_want->attr[i];
        if (a->size != b->size) { compare_said("array size", i, a->size, b->size, FIELD_HEX); wrong = 1; }
        if (!a->size) continue;
        if (a->type != b->type) { compare_said("array type", i, a->type, b->type, FIELD_HEX); wrong = 1; }
        if (s_gpu.inline_active) continue;
        if (a->offset != b->offset) { compare_said("array address", i, a->offset, b->offset, FIELD_HEX); wrong = 1; }
        if (a->stride != b->stride) { compare_said("array stride", i, a->stride, b->stride, FIELD_HEX); wrong = 1; }
    }
    if (s_gpu.uniform_valid != s_want->uniform_valid) {
        compare_said("constant attributes", 0, s_gpu.uniform_valid, s_want->uniform_valid, FIELD_HEX);
        wrong = 1;
    }
    for (i = 0; i < NV_VERTEX_ATTRS; i++)
        if (s_gpu.uniform_valid & s_want->uniform_valid & (1u << i))
            wrong |= compare_words("constant attribute", s_gpu.uniform_attr[i], s_want->uniform_attr[i], 16, FIELD_FLOAT);
    wrong |= COMPARE(SURFACE_FIELDS) | COMPARE(DRAW_FIELDS);
    stages = s_gpu.combiners.control & 15u;
    for (i = 0; i < stages && i < 8; i++) {
        wrong |= compare_words("combiner rgb in", &s_gpu.combiners.rgb_input[i], &s_want->combiners.rgb_input[i], 4, FIELD_HEX);
        wrong |= compare_words("combiner rgb out", &s_gpu.combiners.rgb_output[i], &s_want->combiners.rgb_output[i], 4, FIELD_HEX);
        wrong |= compare_words("combiner alpha in", &s_gpu.combiners.alpha_input[i], &s_want->combiners.alpha_input[i], 4, FIELD_HEX);
        wrong |= compare_words("combiner alpha out", &s_gpu.combiners.alpha_output[i], &s_want->combiners.alpha_output[i], 4, FIELD_HEX);
        wrong |= compare_words("combiner constants", s_gpu.combiners.factors[i], s_want->combiners.factors[i], 32, FIELD_FLOAT);
    }
    wrong |= compare_words("final constants", s_gpu.combiners.factors[8], s_want->combiners.factors[8], 32, FIELD_FLOAT);
    for (stage = 0; stage < 4; stage++) {
        const Texture *a = stage ? &s_gpu.extra_tex[stage - 1] : &s_gpu.tex;
        const Texture *b = stage ? &s_want->extra_tex[stage - 1] : &s_want->tex;
        static const struct { const char *name; size_t offset; } T[] = {
#define T1(f) { "texture " #f, offsetof(Texture, f) }
            T1(control0), T1(offset), T1(raw_format), T1(width), T1(height), T1(addr_u), T1(addr_v), T1(addr_w),
            T1(filter), T1(border_color), T1(color_key), T1(valid),
#undef T1
        };
        if (!((s_gpu.shader_stage_program >> (stage * 5)) & 31u)) continue;
        for (i = 0; i < sizeof T / sizeof *T; i++) {
            uint32_t x, y;
            memcpy(&x, (const uint8_t *)a + T[i].offset, 4);
            memcpy(&y, (const uint8_t *)b + T[i].offset, 4);
            if (x != y) { compare_said(T[i].name, stage, x, y, FIELD_HEX); wrong = 1; }
            if (!i && !(x & 0x40000000u)) break;                   /* the stage is off */
        }
        if (!tex_size_from_format(a->color) && a->pitch != b->pitch) {
            compare_said("texture pitch", stage, a->pitch, b->pitch, FIELD_HEX);
            wrong = 1;
        }
        wrong |= compare_words("texture bump", a->bump_matrix, b->bump_matrix, 24, FIELD_FLOAT);
    }
    if ((s_gpu.transform_execution_mode & 3u) == 2u) {
        uint32_t slot;
        for (slot = s_gpu.vp_start; slot < 136; slot++) {
            if (compare_words("vertex program", s_gpu.vp_program[slot], s_want->vp_program[slot], 16, FIELD_HEX)) { wrong = 1; break; }
            if (s_gpu.vp_program[slot][3] & 1u) break;
        }
        for (i = 0; i < 192; i++)
            if (memcmp(s_gpu.vp_constants[i], s_want->vp_constants[i], 16)) {
                static const char *const component[4] = {"constant x", "constant y", "constant z", "constant w"};
                uint32_t c, differs = 0;
                for (c = 0; c < 4; c++) {
                    uint32_t x, y;
                    memcpy(&x, &s_gpu.vp_constants[i][c], 4);
                    memcpy(&y, &s_want->vp_constants[i][c], 4);
                    if (x != y && !compare_close(x, y)) { compare_said(component[c], i, x, y, FIELD_FLOAT); differs = 1; break; }
                }
                if (!differs) continue;
                wrong = 1;
                break;
            }
    } else {
        wrong |= COMPARE(FIXED_FIELDS);
        wrong |= compare_words("fixed constants", s_gpu.vp_constants, s_want->vp_constants, 60 * 16, FIELD_FLOAT);
        if (s_gpu.lighting_enable) {
            wrong |= COMPARE(LIT_FIELDS);
            for (i = 0; i < 8; i++) {
                if (!((s_gpu.light_enable_mask >> (i * 2)) & 3u)) continue;
#define L1(f, n) wrong |= compare_words(#f, s_gpu.f[i], s_want->f[i], (n) * 4, FIELD_FLOAT)
                L1(light_ambient, 3); L1(light_diffuse, 3); L1(light_specular, 3);
                L1(light_local_position, 4); L1(light_local_attenuation, 3);
                L1(light_infinite_direction, 3); L1(light_infinite_half_vector, 3); L1(light_spot_direction, 4);
#undef L1
            }
        }
    }
    compare_finish(record, wrong);
}

static void compare_clear(uint32_t flags)
{
    const GpuRecord *record;
    int wrong = 0;
    if (!compare_advance(GPU_OP_CLEAR, &record)) { compare_finish(NULL, 1); return; }
    if (record->data[0] != flags) { compare_said("clear flags", 0, flags, record->data[0], FIELD_HEX); wrong = 1; }
    wrong |= COMPARE(SURFACE_FIELDS) | COMPARE(CLEAR_FIELDS);
    compare_finish(record, wrong);
}

static void compare_present(void)
{
    const GpuRecord *record;
    int found = compare_advance(GPU_OP_PRESENT, &record);
    compare_finish(found ? record : NULL, !found);
}
