/* Image files for textures: PNG read and written, DDS read, the console's
 * block-compressed formats decoded, and mip levels made. No library, no
 * dependence on the rest: pixels are B8G8R8A8 (0xAARRGGBB), rows top down.
 * What is read may come from anyone: every size is checked. */
#ifndef TEXTURE_IMAGE_H
#define TEXTURE_IMAGE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TEXTURE_IMAGE_MAX 8192u      /* either side */
#define TEXTURE_IMAGE_LEVELS 14u

enum { TEXTURE_IMAGE_BGRA, TEXTURE_IMAGE_BC1, TEXTURE_IMAGE_BC2, TEXTURE_IMAGE_BC3, TEXTURE_IMAGE_BC7 };

typedef struct TextureImage {
    uint32_t width, height, levels, format;
    int has_alpha;       /* the file has an alpha channel (PNG) */
    uint8_t *data;       /* malloc'ed: each level after the one before */
    size_t size;
} TextureImage;

/* A file's bytes, told apart by how they begin. 0 and why not (never NULL) if
 * it cannot be used. A PNG gives one level, a DDS those it has. */
int texture_image_read(const uint8_t *file, size_t size, TextureImage *image, const char **why);
/* A PNG of the pixels (malloc'ed), with alpha or without; NULL: no memory. */
uint8_t *texture_image_png(const uint32_t *pixels, uint32_t width, uint32_t height, int alpha, size_t *size);
/* One level of BC1, BC2 or BC3 to pixels; `size` bytes must hold it. */
int texture_image_unblock(uint32_t format, const uint8_t *data, size_t size, uint32_t width, uint32_t height, uint32_t *pixels);
/* The bytes of a level, and of all from it down. */
size_t texture_image_level_bytes(uint32_t format, uint32_t width, uint32_t height);
/* A one-level BGRA image given `levels` in all (fewer if it gets to 1x1). */
int texture_image_make_levels(TextureImage *image, uint32_t levels);
/* The alpha of another picture of the same thing, at any size, smoothly. */
void texture_image_take_alpha(TextureImage *image, const uint32_t *from, uint32_t width, uint32_t height);
/* Raw deflate data (RFC 1951), as in a zip file: exactly `size` bytes into
 * `out`; 0 if the data does not have them. */
int texture_image_inflate(const uint8_t *data, size_t length, uint8_t *out, size_t size);

#ifdef __cplusplus
}
#endif
#endif
