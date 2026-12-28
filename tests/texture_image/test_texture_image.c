/* texture_image.c: what it writes it reads back, damaged files are refused
 * without harm, and mip levels keep a cut-out's share.
 *
 *   cc -I../../src/kernel -fsanitize=address,undefined test_texture_image.c ../../src/kernel/texture_image.c
 *
 * With arguments, each file named is read and its pixels written to
 * <file>.bgra (width, height, then the pixels), to compare with another reader. */
#include "texture_image.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
static uint32_t seed = 12345;
static void check(const char *what, int good) { if (!good) { printf("FAIL: %s\n", what); failures++; } }
static uint32_t any(void) { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed; }

static void put32(uint8_t *at, uint32_t value) { at[0] = (uint8_t)value; at[1] = (uint8_t)(value >> 8); at[2] = (uint8_t)(value >> 16); at[3] = (uint8_t)(value >> 24); }

static void round_trips(void)
{
    static const uint32_t sizes[][2] = {{1,1},{2,1},{1,7},{4,4},{33,17},{128,64},{300,211},{512,512}};
    unsigned s, kind, alpha;
    for (s = 0; s < sizeof sizes / sizeof *sizes; s++) for (kind = 0; kind < 4; kind++) for (alpha = 0; alpha < 2; alpha++) {
        uint32_t w = sizes[s][0], h = sizes[s][1], i;
        uint32_t *pixels = (uint32_t *)malloc((size_t)w * h * 4);
        size_t size;
        uint8_t *file;
        TextureImage image;
        const char *why;
        for (i = 0; i < w * h; i++) {
            pixels[i] = kind == 0 ? 0xFF336699u : kind == 1 ? any() : kind == 2 ? (i % w) * 0x010203u + (i / w << 24) : (any() % 9 ? 0x80FF0000u : any());
            if (!alpha) pixels[i] |= 0xFF000000u;
        }
        file = texture_image_png(pixels, w, h, (int)alpha, &size);
        check("PNG written", file != NULL);
        if (file && texture_image_read(file, size, &image, &why)) {
            check("read back the same", image.width == w && image.height == h && image.has_alpha == (int)alpha * image.has_alpha &&
                  !memcmp(image.data, pixels, (size_t)w * h * 4));
            check("knows if it has alpha", !image.has_alpha == !alpha);
            free(image.data);
        } else check("read back", 0);
        free(file); free(pixels);
    }
}

static void damaged(unsigned rounds)
{
    uint32_t pixels[40 * 30];
    size_t size, dds_size = 128 + 16 * 16 + 4 * 16 + 16 + 16;
    uint8_t *file, *copy, *dds = (uint8_t *)calloc(1, dds_size);
    unsigned round, i, read = 0;
    for (i = 0; i < 40 * 30; i++) pixels[i] = i % 7 ? 0xFF102030u * (i / 40) : any();
    file = texture_image_png(pixels, 40, 30, 1, &size);
    memcpy(dds, "DDS ", 4); put32(dds + 4, 124); put32(dds + 12, 16); put32(dds + 16, 16); put32(dds + 28, 3);
    put32(dds + 80, 4); memcpy(dds + 84, "DXT5", 4);
    {
        TextureImage image;
        const char *why;
        check("DDS read", texture_image_read(dds, dds_size, &image, &why) && image.levels == 3 && image.format == TEXTURE_IMAGE_BC3 && image.size == 336);
        free(image.data);
        check("DDS cut short: the levels it has", texture_image_read(dds, 128 + 256 + 64, &image, &why) && image.levels == 2);
        free(image.data);
        check("DDS with nothing in it", !texture_image_read(dds, 140, &image, &why));
    }
    for (round = 0; round < rounds; round++) {
        const uint8_t *from = round & 1 ? dds : file;
        size_t length = round & 1 ? dds_size : size, cut = any() % 4 ? length : any() % (length + 1);
        TextureImage image;
        const char *why = NULL;
        copy = (uint8_t *)malloc(cut ? cut : 1);
        memcpy(copy, from, cut);
        for (i = any() % 6; i-- && cut;) copy[any() % (any() % 2 ? cut : cut < 60 ? cut : 60)] = (uint8_t)any();
        if (texture_image_read(copy, cut, &image, &why)) { read++; free(image.data); }
        else check("says why", why != NULL);
        free(copy);
    }
    printf("%u damaged files, %u still readable\n", rounds, read);
    free(file); free(dds);
}

static void levels(void)
{
    TextureImage image = {64, 32, 1, TEXTURE_IMAGE_BGRA, 1, NULL, 64 * 32 * 4};
    uint32_t *pixels, i, w = 64, h = 32, level, small[4] = {0, 0xFF000000u, 0, 0xFF000000u};
    size_t at = 0;
    double first = 0;
    image.data = (uint8_t *)malloc(image.size);
    pixels = (uint32_t *)image.data;
    for (i = 0; i < 64 * 32; i++) pixels[i] = any() % 4 ? 0x00000000u : 0xFF40C020u;   /* thin leaves over black */
    check("levels made", texture_image_make_levels(&image, 5) && image.levels == 5 && image.size == 4 * (2048 + 512 + 128 + 32 + 8));
    for (level = 0; level < image.levels; level++) {
        unsigned solid = 0, dark = 0;
        pixels = (uint32_t *)(image.data + at);
        for (i = 0; i < w * h; i++) {
            solid += pixels[i] >> 24 >= 128;
            dark += pixels[i] >> 24 >= 128 && (pixels[i] & 0xFFFFFF) != 0x40C020;
        }
        if (!level) first = (double)solid / (w * h);
        else if (level < 4) check("a cut-out keeps its share", (double)solid / (w * h) > first - 0.02 && (double)solid / (w * h) < first + 0.2);
        check("no dark edges", !dark);
        at += (size_t)w * h * 4; w /= 2; h /= 2;
    }
    free(image.data);
    image.width = image.height = 4; image.levels = 1; image.size = 64; image.data = (uint8_t *)malloc(64);
    memset(image.data, 0x55, 64);
    texture_image_take_alpha(&image, small, 2, 2);
    pixels = (uint32_t *)image.data;
    check("alpha from another size", pixels[0] == 0x00555555u && pixels[1] >> 24 == 64 && pixels[2] >> 24 == 191 && pixels[15] == 0xFF555555u);
    free(image.data);
}

int main(int argc, char **argv)
{
    int i;
    for (i = 1; i < argc; i++) {
        FILE *f = fopen(argv[i], "rb");
        uint8_t *data = (uint8_t *)malloc(64 << 20);
        size_t size = f ? fread(data, 1, 64 << 20, f) : 0;
        TextureImage image;
        const char *why;
        char name[600];
        if (f) fclose(f);
        if (!texture_image_read(data, size, &image, &why)) printf("%s: %s\n", argv[i], why);
        else {
            snprintf(name, sizeof name, "%s.bgra", argv[i]);
            if ((f = fopen(name, "wb")) != NULL) { fwrite(&image.width, 4, 2, f); fwrite(image.data, 1, image.size, f); fclose(f); }
            free(image.data);
        }
        free(data);
    }
    if (argc > 1) return 0;
    round_trips();
    damaged(200000);
    levels();
    printf("texture_image: %s\n", failures ? "FAILED" : "passed");
    return failures != 0;
}
