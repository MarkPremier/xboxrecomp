/* Image files for textures (see texture_image.h). */
#include "texture_image.h"

#include <stdlib.h>
#include <string.h>

/* ---- inflate (RFC 1951) ---- */

typedef struct Bits {
    const uint8_t *at, *end;
    uint64_t hold;
    unsigned count;      /* bits in hold */
    unsigned missing;    /* bits given past the end, as zeros */
} Bits;

static void bits_fill(Bits *bits)
{
    while (bits->count <= 56) {
        if (bits->at < bits->end) bits->hold |= (uint64_t)*bits->at++ << bits->count;
        else bits->missing += 8;
        bits->count += 8;
    }
}

static uint32_t bits_take(Bits *bits, unsigned count)
{
    uint32_t value;
    if (bits->count < count) bits_fill(bits);
    value = (uint32_t)(bits->hold & ((1ull << count) - 1));
    bits->hold >>= count;
    bits->count -= count;
    return value;
}

/* Read past its end: by more than what was only looked at. */
static int bits_over(const Bits *bits) { return bits->missing > bits->count; }

#define FAST 10
typedef struct Codes {
    uint16_t fast[1 << FAST];        /* length << 9 | symbol; 0: longer, or none */
    uint16_t count[16], symbol[288];
} Codes;

static unsigned reversed(unsigned code, unsigned length)
{
    unsigned result = 0;
    while (length--) { result = result << 1 | (code & 1); code >>= 1; }
    return result;
}

/* 0 if more codes are asked for than there are. */
static int codes_make(Codes *codes, const uint8_t *lengths, unsigned count)
{
    uint16_t offset[16], next[16];
    unsigned index, length, code = 0;
    int left = 1;
    memset(codes, 0, sizeof *codes);
    for (index = 0; index < count; index++) codes->count[lengths[index]]++;
    codes->count[0] = 0;
    for (length = 1; length < 16; length++) {
        left = left * 2 - codes->count[length];
        if (left < 0) return 0;
    }
    offset[0] = offset[1] = 0; next[0] = 0;
    for (length = 1; length < 16; length++) {
        if (length < 15) offset[length + 1] = (uint16_t)(offset[length] + codes->count[length]);
        code = (code + (length > 1 ? codes->count[length - 1] : 0u)) << 1;
        next[length] = (uint16_t)code;
    }
    for (index = 0; index < count; index++) {
        if (!(length = lengths[index])) continue;
        codes->symbol[offset[length]++] = (uint16_t)index;
        code = next[length]++;
        if (length <= FAST) {
            unsigned at = reversed(code, length);
            for (; at < 1u << FAST; at += 1u << length) codes->fast[at] = (uint16_t)(length << 9 | index);
        }
    }
    return 1;
}

static int codes_take(const Codes *codes, Bits *bits)
{
    uint16_t entry;
    int code = 0, first = 0, index = 0;
    unsigned length;
    if (bits->count < 16) bits_fill(bits);
    entry = codes->fast[bits->hold & ((1u << FAST) - 1)];
    if (entry) {
        bits->hold >>= entry >> 9;
        bits->count -= entry >> 9;
        return entry & 511;
    }
    for (length = 1; length < 16; length++) {
        int count = codes->count[length];
        code |= (int)(bits->hold >> (length - 1) & 1);
        if (code - count < first) {
            bits->hold >>= length;
            bits->count -= length;
            return codes->symbol[index + (code - first)];
        }
        index += count;
        first = (first + count) << 1;
        code <<= 1;
    }
    return -1;
}

static const uint16_t k_length_base[29] = {3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258};
static const uint8_t k_length_bits[29] = {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
static const uint16_t k_distance_base[30] = {1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577};
static const uint8_t k_distance_bits[30] = {0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13};
static const uint8_t k_length_order[19] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};

int texture_image_inflate(const uint8_t *data, size_t length, uint8_t *out, size_t size)
{
    Bits bits = {0};
    Codes *literal, *distance;
    size_t done = 0;
    int last = 0, good = 0;
    if (!(literal = (Codes *)malloc(2 * sizeof *literal))) return 0;
    distance = literal + 1;
    bits.at = data; bits.end = data + length;
    while (!last && done < size) {
        unsigned kind;
        uint8_t lengths[320];
        last = (int)bits_take(&bits, 1);
        kind = bits_take(&bits, 2);
        if (kind == 0) {
            uint32_t count;
            bits_take(&bits, bits.count & 7);
            count = bits_take(&bits, 16);
            if ((count ^ bits_take(&bits, 16)) != 0xFFFF || bits_over(&bits) || count > size - done) goto done;
            while (count && bits.count) { out[done++] = (uint8_t)bits_take(&bits, 8); count--; if (bits_over(&bits)) goto done; }
            if (count > (size_t)(bits.end - bits.at)) goto done;
            memcpy(out + done, bits.at, count);
            bits.at += count; done += count;
            continue;
        }
        if (kind == 3) goto done;
        if (kind == 1) {
            memset(lengths, 8, 144); memset(lengths + 144, 9, 112); memset(lengths + 256, 7, 24); memset(lengths + 280, 8, 8);
            codes_make(literal, lengths, 288);
            memset(lengths, 5, 30);
            codes_make(distance, lengths, 30);
        } else {
            unsigned literals = bits_take(&bits, 5) + 257, distances = bits_take(&bits, 5) + 1, given = bits_take(&bits, 4) + 4, index;
            if (literals > 286 || distances > 30) goto done;
            memset(lengths, 0, 19);
            for (index = 0; index < given; index++) lengths[k_length_order[index]] = (uint8_t)bits_take(&bits, 3);
            if (!codes_make(literal, lengths, 19)) goto done;
            for (index = 0; index < literals + distances;) {
                int symbol = codes_take(literal, &bits);
                uint8_t value = 0;
                unsigned repeat;
                if (symbol < 0 || bits_over(&bits)) goto done;
                if (symbol < 16) { lengths[index++] = (uint8_t)symbol; continue; }
                if (symbol == 16) {
                    if (!index) goto done;
                    value = lengths[index - 1];
                    repeat = 3 + bits_take(&bits, 2);
                } else repeat = symbol == 17 ? 3 + bits_take(&bits, 3) : 11 + bits_take(&bits, 7);
                if (index + repeat > literals + distances) goto done;
                while (repeat--) lengths[index++] = value;
            }
            if (!codes_make(literal, lengths, literals) || !codes_make(distance, lengths + literals, distances)) goto done;
        }
        for (;;) {
            int symbol = codes_take(literal, &bits);
            size_t count, back;
            if (symbol < 0 || bits_over(&bits)) goto done;
            if (symbol < 256) {
                if (done == size) goto done;
                out[done++] = (uint8_t)symbol;
                continue;
            }
            if (symbol == 256) break;
            if ((symbol -= 257) >= 29) goto done;
            count = k_length_base[symbol] + bits_take(&bits, k_length_bits[symbol]);
            symbol = codes_take(distance, &bits);
            if (symbol < 0 || symbol >= 30) goto done;
            back = k_distance_base[symbol] + bits_take(&bits, k_distance_bits[symbol]);
            if (bits_over(&bits) || back > done || count > size - done) goto done;
            if (back >= count) { memcpy(out + done, out + done - back, count); done += count; }
            else while (count--) { out[done] = out[done - back]; done++; }
        }
    }
    good = done == size;
done:
    free(literal);
    return good;
}

/* The same with zlib's two bytes in front (RFC 1950), as in a PNG. */
static int inflate_all(const uint8_t *data, size_t length, uint8_t *out, size_t size)
{
    if (length < 2 || (data[0] & 15) != 8 || (data[1] & 32) || ((unsigned)data[0] << 8 | data[1]) % 31) return 0;
    return texture_image_inflate(data + 2, length - 2, out, size);
}

/* ---- PNG read ---- */

static uint32_t big32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint32_t little32(const uint8_t *p) { return (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0]; }

static uint8_t paeth(int a, int b, int c)
{
    int p = a + b - c, pa = abs(p - a), pb = abs(p - b), pc = abs(p - c);
    return (uint8_t)(pa <= pb && pa <= pc ? a : pb <= pc ? b : c);
}

static int unfilter(uint8_t *row, const uint8_t *above, size_t bytes, size_t step, unsigned filter)
{
    size_t i;
    switch (filter) {
    case 0: break;
    case 1: for (i = step; i < bytes; i++) row[i] = (uint8_t)(row[i] + row[i - step]); break;
    case 2: if (above) for (i = 0; i < bytes; i++) row[i] = (uint8_t)(row[i] + above[i]); break;
    case 3:
        for (i = 0; i < bytes; i++) row[i] = (uint8_t)(row[i] + ((i >= step ? row[i - step] : 0) + (above ? above[i] : 0)) / 2);
        break;
    case 4:
        for (i = 0; i < bytes; i++)
            row[i] = (uint8_t)(row[i] + paeth(i >= step ? row[i - step] : 0, above ? above[i] : 0, above && i >= step ? above[i - step] : 0));
        break;
    default: return 0;
    }
    return 1;
}

static int png_read(const uint8_t *file, size_t size, TextureImage *image, const char **why)
{
    static const uint8_t channels[7] = {1, 0, 3, 1, 2, 0, 4};
    static const uint8_t passes[8][4] = {{0,0,8,8},{4,0,8,8},{0,4,4,8},{2,0,4,4},{0,2,2,4},{1,0,2,2},{0,1,1,2},{0,0,1,1}};
    uint32_t palette[256], width, height, depth, kind, pass, first, last, transparent = 0;
    uint16_t key[3] = {0};
    uint8_t *packed = NULL, *raw = NULL, *row;
    uint32_t *pixels = NULL;
    size_t at = 8, packed_size = 0, raw_size = 0, colors = 0;
    unsigned bits, i;
    int good = 0, ended = 0;
    *why = "damaged PNG";
    if (size < 33 || big32(file + 8) != 13 || memcmp(file + 12, "IHDR", 4)) return 0;
    width = big32(file + 16); height = big32(file + 20); depth = file[24]; kind = file[25];
    if (!width || !height || width > TEXTURE_IMAGE_MAX || height > TEXTURE_IMAGE_MAX) { *why = "too large (8192 at most)"; return 0; }
    if (kind > 6 || !channels[kind] || file[26] || file[27] || file[28] > 1 ||
            !(depth == 8 || (depth == 16 && kind != 3) || ((depth == 1 || depth == 2 || depth == 4) && (kind == 0 || kind == 3)))) return 0;
    bits = depth * channels[kind];
    first = file[28] ? 0 : 7; last = file[28] ? 6 : 7;
    for (i = 0; i < 256; i++) palette[i] = 0xFF000000u;
    if (!(packed = (uint8_t *)malloc(size))) goto done;
    while (!ended && at + 12 <= size) {
        uint32_t length = big32(file + at);
        const uint8_t *type = file + at + 4, *data = file + at + 8;
        if (length > size - at - 12) goto done;
        if (!memcmp(type, "PLTE", 4)) {
            colors = length / 3 > 256 ? 256 : length / 3;
            for (i = 0; i < colors; i++)
                palette[i] = (palette[i] & 0xFF000000u) | (uint32_t)data[3 * i] << 16 | (uint32_t)data[3 * i + 1] << 8 | data[3 * i + 2];
        } else if (!memcmp(type, "tRNS", 4)) {
            if (kind == 3) {
                for (i = 0; i < length && i < 256; i++) palette[i] = (palette[i] & 0xFFFFFFu) | (uint32_t)data[i] << 24;
                transparent = 1;
            } else if (length >= 2u * channels[kind] && (kind == 0 || kind == 2)) {
                for (i = 0; i < channels[kind]; i++) key[i] = (uint16_t)(data[2 * i] << 8 | data[2 * i + 1]);
                transparent = 1;
            }
        } else if (!memcmp(type, "IDAT", 4)) {
            memcpy(packed + packed_size, data, length);
            packed_size += length;
        } else if (!memcmp(type, "IEND", 4)) ended = 1;
        at += (size_t)length + 12;
    }
    for (pass = first; pass <= last; pass++) {
        size_t across = (width + passes[pass][2] - 1u - passes[pass][0]) / passes[pass][2];
        size_t down = (height + passes[pass][3] - 1u - passes[pass][1]) / passes[pass][3];
        if (across && down) raw_size += (1 + (across * bits + 7) / 8) * down;
    }
    if (!(raw = (uint8_t *)malloc(raw_size)) || !(pixels = (uint32_t *)malloc((size_t)width * height * 4))) { *why = "no memory"; goto done; }
    if (!inflate_all(packed, packed_size, raw, raw_size)) goto done;
    row = raw;
    for (pass = first; pass <= last; pass++) {
        size_t across = (width + passes[pass][2] - 1u - passes[pass][0]) / passes[pass][2];
        size_t down = (height + passes[pass][3] - 1u - passes[pass][1]) / passes[pass][3], x, y, bytes = (across * bits + 7) / 8;
        const uint8_t *above = NULL;
        if (!across || !down) continue;
        for (y = 0; y < down; y++, above = row + 1, row += 1 + bytes) {
            const uint8_t *p = row + 1;
            uint32_t *out = pixels + (y * passes[pass][3] + passes[pass][1]) * width + passes[pass][0];
            unsigned step = depth == 16 ? 2 : 1;
            if (!unfilter(row + 1, above, bytes, bits < 8 ? 1 : bits / 8, *row)) goto done;
            for (x = 0; x < across; x++, out += passes[pass][2]) {
                uint32_t r, g, b, a = 255;
                if (depth < 8) {
                    unsigned value = p[x * depth / 8] >> (8 - depth - x * depth % 8) & ((1u << depth) - 1);
                    if (kind == 3) { *out = palette[value]; continue; }
                    if (transparent && value == key[0]) a = 0;
                    r = g = b = value * 255 / ((1u << depth) - 1);
                } else if (kind == 3) { *out = palette[p[x]]; continue; }
                else {
                    const uint8_t *q = p + x * bits / 8;
                    r = q[0];
                    g = b = r;
                    if (kind & 2) { g = q[step]; b = q[2 * step]; }
                    if (kind & 4) a = q[(channels[kind] - 1) * step];
                    else if (transparent) {
                        for (i = 0; i < channels[kind]; i++)
                            if ((depth == 16 ? (unsigned)(q[2 * i] << 8 | q[2 * i + 1]) : q[i]) != key[i]) break;
                        if (i == channels[kind]) a = 0;
                    }
                }
                *out = a << 24 | r << 16 | g << 8 | b;
            }
        }
    }
    image->width = width; image->height = height; image->levels = 1; image->format = TEXTURE_IMAGE_BGRA;
    image->has_alpha = (kind & 4) || transparent;
    image->data = (uint8_t *)pixels; image->size = (size_t)width * height * 4;
    pixels = NULL;
    good = 1;
done:
    free(packed); free(raw); free(pixels);
    return good;
}

/* ---- DDS read ---- */

size_t texture_image_level_bytes(uint32_t format, uint32_t width, uint32_t height)
{
    if (format == TEXTURE_IMAGE_BGRA) return (size_t)width * height * 4;
    return (size_t)((width + 3) / 4) * ((height + 3) / 4) * (format == TEXTURE_IMAGE_BC1 ? 8 : 16);
}

static int dds_read(const uint8_t *file, size_t size, TextureImage *image, const char **why)
{
    uint32_t width, height, levels, flags, code, format, level, w, h, red = 0;
    size_t at = 128, bytes = 0, index;
    *why = "damaged DDS";
    if (size < 128 || little32(file + 4) != 124) return 0;
    height = little32(file + 12); width = little32(file + 16); levels = little32(file + 28);
    flags = little32(file + 80); code = little32(file + 84);
    if (!width || !height || width > TEXTURE_IMAGE_MAX || height > TEXTURE_IMAGE_MAX) { *why = "too large (8192 at most)"; return 0; }
    *why = "a kind of DDS not known here (BC1, BC2, BC3, BC7 and 32-bit are)";
    if (little32(file + 112) & 0x200200u) return 0;   /* a cube or a volume */
    if (flags & 4) {
        if (code == 0x31545844u) format = TEXTURE_IMAGE_BC1;
        else if (code == 0x33545844u) format = TEXTURE_IMAGE_BC2;
        else if (code == 0x35545844u) format = TEXTURE_IMAGE_BC3;
        else if (code == 0x30315844u && size >= 148) {   /* DX10 */
            uint32_t kind = little32(file + 128);
            at = 148;
            if (kind == 71 || kind == 72) format = TEXTURE_IMAGE_BC1;
            else if (kind == 74 || kind == 75) format = TEXTURE_IMAGE_BC2;
            else if (kind == 77 || kind == 78) format = TEXTURE_IMAGE_BC3;
            else if (kind == 98 || kind == 99) format = TEXTURE_IMAGE_BC7;
            else if (kind == 87 || kind == 91 || kind == 28 || kind == 29) { format = TEXTURE_IMAGE_BGRA; red = kind < 30; }
            else return 0;
        } else return 0;
    } else if ((flags & 0x40) && little32(file + 88) == 32 && little32(file + 96) == 0xFF00) {
        format = TEXTURE_IMAGE_BGRA;
        red = little32(file + 92) == 0xFF;
    } else return 0;
    if (format != TEXTURE_IMAGE_BGRA && ((width | height) & 3)) { *why = "a compressed DDS must be a multiple of 4 wide and high"; return 0; }
    if (!levels) levels = 1;
    for (level = 0, w = width, h = height; level < levels && level < TEXTURE_IMAGE_LEVELS; level++) {
        size_t more = texture_image_level_bytes(format, w, h);
        if (more > size - at - bytes) break;
        bytes += more;
        if (w == 1 && h == 1) { level++; break; }
        if (w > 1) w >>= 1;
        if (h > 1) h >>= 1;
    }
    if (!level) { *why = "damaged DDS"; return 0; }
    if (!(image->data = (uint8_t *)malloc(bytes))) { *why = "no memory"; return 0; }
    memcpy(image->data, file + at, bytes);
    if (red) for (index = 0; index < bytes; index += 4) {
        uint8_t swap = image->data[index];
        image->data[index] = image->data[index + 2]; image->data[index + 2] = swap;
    }
    if (format == TEXTURE_IMAGE_BGRA && (flags & 0x40) && !(flags & 1))
        for (index = 3; index < bytes; index += 4) image->data[index] = 255;
    image->width = width; image->height = height; image->levels = level; image->format = format;
    image->has_alpha = 1;
    image->size = bytes;
    return 1;
}

int texture_image_read(const uint8_t *file, size_t size, TextureImage *image, const char **why)
{
    static const uint8_t png[8] = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
    memset(image, 0, sizeof *image);
    if (size >= 8 && !memcmp(file, png, 8)) return png_read(file, size, image, why);
    if (size >= 4 && !memcmp(file, "DDS ", 4)) return dds_read(file, size, image, why);
    *why = "not a PNG or DDS file";
    return 0;
}

/* ---- block compression ---- */

static uint32_t from565(unsigned c)
{
    unsigned r = c >> 11, g = c >> 5 & 63, b = c & 31;
    return (r << 3 | r >> 2) << 16 | (g << 2 | g >> 4) << 8 | (b << 3 | b >> 2);
}

static uint32_t between(uint32_t a, uint32_t b, unsigned x, unsigned y, unsigned of)
{
    uint32_t result = 0;
    int shift;
    for (shift = 0; shift < 24; shift += 8) result |= ((a >> shift & 255) * x + (b >> shift & 255) * y + of / 2) / of << shift;
    return result;
}

int texture_image_unblock(uint32_t format, const uint8_t *data, size_t size, uint32_t width, uint32_t height, uint32_t *pixels)
{
    uint32_t bx, by, i;
    if (format < TEXTURE_IMAGE_BC1 || format > TEXTURE_IMAGE_BC3 || size < texture_image_level_bytes(format, width, height)) return 0;
    for (by = 0; by < height; by += 4)
        for (bx = 0; bx < width; bx += 4) {
            uint32_t color[4], alpha[16], indices;
            unsigned c0, c1;
            for (i = 0; i < 16; i++) alpha[i] = 255;
            if (format == TEXTURE_IMAGE_BC2) for (i = 0; i < 16; i++) alpha[i] = (data[i / 2] >> (i & 1) * 4 & 15) * 17u;
            else if (format == TEXTURE_IMAGE_BC3) {
                uint64_t picks = 0;
                uint32_t a[8];
                a[0] = data[0]; a[1] = data[1];
                for (i = 2; i < 8; i++)
                    a[i] = a[0] > a[1] ? (a[0] * (8 - i) + a[1] * (i - 1) + 3) / 7 :
                           i < 6 ? (a[0] * (6 - i) + a[1] * (i - 1) + 2) / 5 : i == 6 ? 0 : 255;
                for (i = 0; i < 6; i++) picks |= (uint64_t)data[2 + i] << 8 * i;
                for (i = 0; i < 16; i++) alpha[i] = a[picks >> 3 * i & 7];
            }
            if (format != TEXTURE_IMAGE_BC1) data += 8;
            c0 = data[0] | (unsigned)data[1] << 8; c1 = data[2] | (unsigned)data[3] << 8;
            indices = little32(data + 4);
            data += 8;
            color[0] = from565(c0); color[1] = from565(c1);
            if (c0 > c1 || format != TEXTURE_IMAGE_BC1) {
                color[2] = between(color[0], color[1], 2, 1, 3);
                color[3] = between(color[0], color[1], 1, 2, 3);
            } else {
                color[2] = between(color[0], color[1], 1, 1, 2);
                color[3] = 0;
                for (i = 0; i < 16; i++) if ((indices >> 2 * i & 3) == 3) alpha[i] = 0;
            }
            for (i = 0; i < 16; i++) {
                uint32_t x = bx + (i & 3), y = by + (i >> 2);
                if (x < width && y < height) pixels[(size_t)y * width + x] = alpha[i] << 24 | color[indices >> 2 * i & 3];
            }
        }
    return 1;
}

/* ---- levels ---- */

/* The share of a level's pixels a cut-out's test at one half would keep,
 * with its alpha times `scale`/256. */
static double kept(const uint32_t *pixels, size_t count, uint32_t scale)
{
    size_t index, solid = 0;
    for (index = 0; index < count; index++) solid += (pixels[index] >> 24) * scale >= 128u * 256u;
    return (double)solid / (double)count;
}

/* Each level from the one above, two by two. A cut-out's (a leaf, a grille:
 * nearly all of it either solid or clear) pixels count by how solid they are,
 * as what lies in a leaf's gaps is often black and made dark edges; and it
 * keeps its share of solid pixels, or it thins out and flickers in the
 * distance. Other alpha may be no transparency at all (a gloss mask). */
int texture_image_make_levels(TextureImage *image, uint32_t levels)
{
    uint32_t w = image->width, h = image->height, level = 1, made = 1;
    size_t bytes = (size_t)w * h * 4, at = 0, count = (size_t)w * h, index, middling = 0, clear = 0;
    uint8_t *data;
    double share;
    int cut;
    if (image->format != TEXTURE_IMAGE_BGRA || image->levels != 1) return 0;
    while (made < levels && made < TEXTURE_IMAGE_LEVELS && (w > 1 || h > 1)) {
        w = w > 1 ? w >> 1 : 1; h = h > 1 ? h >> 1 : 1;
        bytes += (size_t)w * h * 4; made++;
    }
    if (made == 1) return 1;
    if (!(data = (uint8_t *)realloc(image->data, bytes))) return 0;
    image->data = data; image->size = bytes; image->levels = made;
    for (index = 0; index < count; index++) {
        uint32_t alpha = ((const uint32_t *)data)[index] >> 24;
        middling += alpha > 24 && alpha < 232;
        clear += alpha <= 24;
    }
    cut = clear > count / 64 && middling < count / 4;
    share = cut ? kept((const uint32_t *)data, count, 256) : 0;
    w = image->width; h = image->height;
    for (; level < made; level++) {
        const uint32_t *from = (const uint32_t *)(data + at);
        uint32_t *to = (uint32_t *)(data + at + (size_t)w * h * 4), x, y;
        uint32_t nw = w > 1 ? w >> 1 : 1, nh = h > 1 ? h >> 1 : 1;
        for (y = 0; y < nh; y++)
            for (x = 0; x < nw; x++) {
                uint32_t x0 = w > 1 ? 2 * x : 0, x1 = w > 1 ? x0 + 1 : 0, y0 = h > 1 ? 2 * y : 0, y1 = h > 1 ? y0 + 1 : 0, i;
                uint32_t four[4], alpha = 0, weight = 0, sum[3] = {0, 0, 0}, plain[3] = {0, 0, 0};
                four[0] = from[(size_t)y0 * w + x0]; four[1] = from[(size_t)y0 * w + x1];
                four[2] = from[(size_t)y1 * w + x0]; four[3] = from[(size_t)y1 * w + x1];
                for (i = 0; i < 4; i++) {
                    uint32_t a = cut ? four[i] >> 24 : 255, c;
                    alpha += four[i] >> 24; weight += a;
                    for (c = 0; c < 3; c++) { uint32_t v = four[i] >> 8 * c & 255; sum[c] += v * a; plain[c] += v; }
                }
                for (i = 0; i < 3; i++) sum[i] = weight ? (sum[i] + weight / 2) / weight : (plain[i] + 2) / 4;
                to[(size_t)y * nw + x] = (alpha + 2) / 4 << 24 | sum[2] << 16 | sum[1] << 8 | sum[0];
            }
        at += (size_t)w * h * 4;
        w = nw; h = nh;
    }
    if (cut) {
        /* After all are made: each comes from the untouched one above. */
        at = 0; w = image->width; h = image->height;
        for (level = 1; level < made; level++) {
            uint32_t low = 64, high = 1024, *to;
            at += (size_t)w * h * 4;
            w = w > 1 ? w >> 1 : 1; h = h > 1 ? h >> 1 : 1;
            to = (uint32_t *)(data + at); count = (size_t)w * h;
            while (low < high) {
                uint32_t middle = (low + high) / 2;
                if (kept(to, count, middle) >= share) high = middle; else low = middle + 1;
            }
            for (index = 0; index < count; index++) {
                uint32_t alpha = (to[index] >> 24) * low >> 8;
                to[index] = (to[index] & 0xFFFFFFu) | (alpha > 255 ? 255 : alpha) << 24;
            }
        }
    }
    return 1;
}

void texture_image_take_alpha(TextureImage *image, const uint32_t *from, uint32_t width, uint32_t height)
{
    uint32_t *pixels = (uint32_t *)image->data, x, y;
    if (image->format != TEXTURE_IMAGE_BGRA || !width || !height) return;
    for (y = 0; y < image->height; y++) {
        /* in 1/256ths of the other's pixels, from its centres */
        int64_t down = ((int64_t)(2 * y + 1) * height * 128) / image->height - 128;
        uint32_t y0, y1, fy;
        if (down < 0) down = 0;
        y0 = (uint32_t)(down >> 8); fy = (uint32_t)(down & 255);
        y1 = y0 + 1 < height ? y0 + 1 : height - 1;
        for (x = 0; x < image->width; x++) {
            int64_t across = ((int64_t)(2 * x + 1) * width * 128) / image->width - 128;
            uint32_t x0, x1, fx, top, bottom;
            if (across < 0) across = 0;
            x0 = (uint32_t)(across >> 8); fx = (uint32_t)(across & 255);
            x1 = x0 + 1 < width ? x0 + 1 : width - 1;
            top = (from[(size_t)y0 * width + x0] >> 24) * (256 - fx) + (from[(size_t)y0 * width + x1] >> 24) * fx;
            bottom = (from[(size_t)y1 * width + x0] >> 24) * (256 - fx) + (from[(size_t)y1 * width + x1] >> 24) * fx;
            pixels[(size_t)y * image->width + x] = (pixels[(size_t)y * image->width + x] & 0xFFFFFFu) |
                ((top * (256 - fy) + bottom * fy + 32768) >> 16) << 24;
        }
    }
    image->has_alpha = 1;
}

/* ---- PNG written ---- */

typedef struct Out {
    uint8_t *data;
    size_t size, room;
    uint64_t hold;
    unsigned count;
    int failed;
} Out;

static void out_bytes(Out *out, const void *data, size_t size)
{
    if (out->failed) return;
    if (out->size + size > out->room) {
        size_t room = (out->size + size) * 3 / 2 + 1024;
        uint8_t *more = (uint8_t *)realloc(out->data, room);
        if (!more) { out->failed = 1; return; }
        out->data = more; out->room = room;
    }
    memcpy(out->data + out->size, data, size);
    out->size += size;
}

static void out_bits(Out *out, uint32_t value, unsigned count)
{
    out->hold |= (uint64_t)value << out->count;
    out->count += count;
    while (out->count >= 8) {
        uint8_t byte = (uint8_t)out->hold;
        out_bytes(out, &byte, 1);
        out->hold >>= 8;
        out->count -= 8;
    }
}

/* Huffman code lengths of at most `most` bits for these counts. */
static void code_lengths(const uint32_t *counts, unsigned symbols, unsigned most, uint8_t *lengths)
{
    struct { uint64_t weight; int parent; } nodes[2 * 288];
    unsigned order[288], used = 0, i, j, leaf = 0, inner, made;
    unsigned per[33] = {0}, total;
    memset(lengths, 0, symbols);
    for (i = 0; i < symbols; i++) if (counts[i]) {
        for (j = used++; j > 0 && counts[order[j - 1]] > counts[i]; j--) order[j] = order[j - 1];
        order[j] = i;
    }
    if (!used) { lengths[0] = 1; return; }
    if (used == 1) { lengths[order[0]] = 1; return; }
    for (i = 0; i < used; i++) nodes[i].weight = counts[order[i]];
    inner = made = used;
    for (; made < 2 * used - 1; made++) {
        unsigned pick[2];
        for (j = 0; j < 2; j++)
            pick[j] = leaf < used && (inner >= made || nodes[leaf].weight <= nodes[inner].weight) ? leaf++ : inner++;
        nodes[made].weight = nodes[pick[0]].weight + nodes[pick[1]].weight;
        nodes[pick[0]].parent = nodes[pick[1]].parent = (int)made;
    }
    nodes[made - 1].parent = -1;
    for (i = 0; i < used; i++) {
        unsigned depth = 0;
        int at = (int)i;
        while ((at = nodes[at].parent) >= 0) depth++;
        per[depth > most ? most : depth]++;
    }
    /* Too deep a tree cut off: shorter codes made longer until all fit. */
    for (total = 0, i = 1; i <= most; i++) total += per[i] << (most - i);
    while (total > 1u << most) {
        per[most]--;
        for (i = most - 1; !per[i]; i--) {}
        per[i]--;
        per[i + 1] += 2;
        total--;
    }
    for (i = most, j = 0; i > 0; i--) {
        unsigned n = per[i];
        while (n--) lengths[order[j++]] = (uint8_t)i;
    }
}

static void codes_of(const uint8_t *lengths, unsigned symbols, uint16_t *codes)
{
    unsigned length, code = 0, i;
    for (length = 1; length < 16; length++, code <<= 1)
        for (i = 0; i < symbols; i++) if (lengths[i] == length) codes[i] = (uint16_t)reversed(code++, length);
}

static void put_block(Out *out, const uint32_t *tokens, size_t count, int last)
{
    uint32_t literal[288] = {0}, distance[30] = {0}, packed[19] = {0};
    uint8_t lengths[288 + 30], distances[30], small[19];
    uint16_t codes[288] = {0}, distance_codes[30] = {0}, small_codes[19] = {0};
    unsigned literals = 286, distance_count = 30, given = 19, i, all;
    size_t t;
    /* a token: a literal, or 1 << 31 | length symbol << 26 | extra ... kept as length << 16 | distance */
    for (t = 0; t < count; t++) {
        uint32_t token = tokens[t];
        if (token < 256) literal[token]++;
        else {
            unsigned length = token >> 16, back = token & 65535, s = 28, d = 29;
            while (k_length_base[s] > length) s--;
            while (k_distance_base[d] > back) d--;
            literal[257 + s]++; distance[d]++;
        }
    }
    literal[256] = 1;
    code_lengths(literal, 286, 15, lengths);
    code_lengths(distance, 30, 15, distances);
    while (literals > 257 && !lengths[literals - 1]) literals--;
    while (distance_count > 1 && !distances[distance_count - 1]) distance_count--;
    codes_of(lengths, 286, codes);
    codes_of(distances, 30, distance_codes);
    memcpy(lengths + literals, distances, distance_count);
    all = literals + distance_count;
    for (i = 0; i < all; i++) packed[lengths[i]]++;       /* no runs: a few bytes a block */
    code_lengths(packed, 19, 7, small);
    codes_of(small, 19, small_codes);
    while (given > 4 && !small[k_length_order[given - 1]]) given--;
    out_bits(out, (uint32_t)last, 1); out_bits(out, 2, 2);
    out_bits(out, literals - 257, 5); out_bits(out, distance_count - 1, 5); out_bits(out, given - 4, 4);
    for (i = 0; i < given; i++) out_bits(out, small[k_length_order[i]], 3);
    for (i = 0; i < all; i++) out_bits(out, small_codes[lengths[i]], small[lengths[i]]);
    code_lengths(literal, 286, 15, lengths);              /* the distances wrote over its end */
    for (t = 0; t < count; t++) {
        uint32_t token = tokens[t];
        if (token < 256) out_bits(out, codes[token], lengths[token]);
        else {
            unsigned length = token >> 16, back = token & 65535, s = 28, d = 29;
            while (k_length_base[s] > length) s--;
            while (k_distance_base[d] > back) d--;
            out_bits(out, codes[257 + s], lengths[257 + s]);
            out_bits(out, length - k_length_base[s], k_length_bits[s]);
            out_bits(out, distance_codes[d], distances[d]);
            out_bits(out, back - k_distance_base[d], k_distance_bits[d]);
        }
    }
    out_bits(out, codes[256], lengths[256]);
}

#define WINDOW 32767u
#define BLOCK 32768u
static void deflate_all(Out *out, const uint8_t *data, size_t size)
{
    int32_t *head = (int32_t *)malloc((1u << 15) * sizeof *head), *before = (int32_t *)malloc(65536 * sizeof *before);
    uint32_t *tokens = (uint32_t *)malloc(BLOCK * sizeof *tokens), a = 1, b = 0;
    size_t at = 0, count = 0, i;
    uint8_t end[4];
    static const uint8_t begin[2] = {0x78, 0x9C};
    if (!head || !before || !tokens) { out->failed = 1; goto done; }
    memset(head, 255, (1u << 15) * sizeof *head);
    out_bytes(out, begin, 2);
    while (at < size) {
        size_t best = 0, back = 0, step;
        if (at + 4 <= size) {
            uint32_t slot = little32(data + at) * 2654435761u >> 17;
            int32_t other = head[slot];
            int tries = 24;
            size_t most = size - at < 258 ? size - at : 258;
            while (other >= 0 && at - (size_t)other <= WINDOW && tries--) {
                if (!best || data[other + best] == data[at + best]) {
                    size_t length = 0;
                    while (length < most && data[other + length] == data[at + length]) length++;
                    if (length > best) { best = length; back = at - (size_t)other; if (length == most) break; }
                }
                other = before[other & 65535];
            }
        }
        if (best < 4) best = 1;
        tokens[count++] = best > 1 ? (uint32_t)(best << 16 | back) : data[at];
        for (step = 0; step < best; step++, at++)
            if (at + 4 <= size) {
                uint32_t slot = little32(data + at) * 2654435761u >> 17;
                before[at & 65535] = head[slot];
                head[slot] = (int32_t)at;
            }
        if (count == BLOCK || at == size) { put_block(out, tokens, count, at == size); count = 0; }
    }
    if (out->count) out_bits(out, 0, 8 - out->count);
    for (i = 0; i < size;) {
        size_t stop = size - i > 5552 ? i + 5552 : size;
        for (; i < stop; i++) { a += data[i]; b += a; }
        a %= 65521; b %= 65521;
    }
    end[0] = (uint8_t)(b >> 8); end[1] = (uint8_t)b; end[2] = (uint8_t)(a >> 8); end[3] = (uint8_t)a;
    out_bytes(out, end, 4);
done:
    free(head); free(before); free(tokens);
}

static uint32_t crc_of(uint32_t crc, const uint8_t *data, size_t size)
{
    static const uint32_t nibble[16] = {
        0x00000000, 0x1DB71064, 0x3B6E20C8, 0x26D930AC, 0x76DC4190, 0x6B6B51F4, 0x4DB26158, 0x5005713C,
        0xEDB88320, 0xF00F9344, 0xD6D6A3E8, 0xCB61B38C, 0x9B64C2B0, 0x86D3D2D4, 0xA00AE278, 0xBDBDF21C};
    while (size--) {
        crc ^= *data++;
        crc = crc >> 4 ^ nibble[crc & 15];
        crc = crc >> 4 ^ nibble[crc & 15];
    }
    return crc;
}

static void out_big(Out *out, uint32_t value)
{
    uint8_t bytes[4];
    bytes[0] = (uint8_t)(value >> 24); bytes[1] = (uint8_t)(value >> 16); bytes[2] = (uint8_t)(value >> 8); bytes[3] = (uint8_t)value;
    out_bytes(out, bytes, 4);
}

static void out_chunk(Out *out, const char *type, const uint8_t *data, size_t size)
{
    uint32_t crc = crc_of(0xFFFFFFFFu, (const uint8_t *)type, 4);
    out_big(out, (uint32_t)size);
    out_bytes(out, type, 4);
    if (size) out_bytes(out, data, size);
    out_big(out, ~crc_of(crc, data, size));
}

uint8_t *texture_image_png(const uint32_t *pixels, uint32_t width, uint32_t height, int alpha, size_t *size)
{
    static const uint8_t begin[8] = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
    size_t step = alpha ? 4 : 3, bytes = width * step, x;
    uint8_t *raw = (uint8_t *)malloc((bytes + 1) * height), *rows = (uint8_t *)calloc(2, bytes), *attempt = (uint8_t *)malloc(bytes);
    uint8_t header[13], *above, *row;
    Out file = {0}, packed = {0};
    uint32_t y;
    if (!raw || !rows || !attempt) { file.failed = 1; goto done; }
    above = rows; row = rows + bytes;
    for (y = 0; y < height; y++) {
        uint8_t *to = raw + (bytes + 1) * y, *swap;
        uint32_t best = UINT32_MAX;
        unsigned filter;
        for (x = 0; x < width; x++) {
            uint32_t pixel = pixels[(size_t)y * width + x];
            row[x * step] = (uint8_t)(pixel >> 16); row[x * step + 1] = (uint8_t)(pixel >> 8); row[x * step + 2] = (uint8_t)pixel;
            if (alpha) row[x * step + 3] = (uint8_t)(pixel >> 24);
        }
        for (filter = 0; filter < 5; filter++) {   /* the one with the smallest numbers */
            uint32_t sum = 0;
            if (filter == 3) continue;
            for (x = 0; x < bytes; x++) {
                int left = x >= step ? row[x - step] : 0, up = above[x], corner = x >= step ? above[x - step] : 0;
                uint8_t value = (uint8_t)(row[x] - (filter == 1 ? left : filter == 2 ? up : filter == 4 ? paeth(left, up, corner) : 0));
                attempt[x] = value;
                sum += value < 128 ? value : 256u - value;
            }
            if (sum < best) { best = sum; to[0] = (uint8_t)filter; memcpy(to + 1, attempt, bytes); }
        }
        swap = above; above = row; row = swap;
    }
    deflate_all(&packed, raw, (bytes + 1) * height);
    header[0] = (uint8_t)(width >> 24); header[1] = (uint8_t)(width >> 16); header[2] = (uint8_t)(width >> 8); header[3] = (uint8_t)width;
    header[4] = (uint8_t)(height >> 24); header[5] = (uint8_t)(height >> 16); header[6] = (uint8_t)(height >> 8); header[7] = (uint8_t)height;
    header[8] = 8; header[9] = alpha ? 6 : 2; header[10] = header[11] = header[12] = 0;
    out_bytes(&file, begin, 8);
    out_chunk(&file, "IHDR", header, 13);
    out_chunk(&file, "IDAT", packed.data, packed.size);
    out_chunk(&file, "IEND", NULL, 0);
done:
    if (packed.failed) file.failed = 1;
    free(raw); free(rows); free(attempt); free(packed.data);
    if (file.failed) { free(file.data); return NULL; }
    *size = file.size;
    return file.data;
}
