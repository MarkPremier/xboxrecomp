/* The player's texture files read and made ready in the background, for
 * nv2a_gpu.cpp. */
#pragma once
#include "texture_image.h"
#include <string>
#include <vector>

struct TextureRequest {
    uint64_t hash;
    uint32_t list;                              /* handed back, to tell a late one */
    std::string path;
    uint32_t width, height, levels, format;     /* the title's own texture (NV2A format) ... */
    std::vector<uint8_t> original;              /* ... and its first level's bytes */
};

struct TextureLoad {
    uint64_t hash = 0;
    uint32_t list = 0;
    float lod = 0;                              /* its size over the title's, in mip levels */
    TextureImage image = {};                    /* no data: it could not be used, and the log says why */
    TextureLoad() = default;
    TextureLoad(const TextureLoad &) = delete;
    TextureLoad &operator=(const TextureLoad &) = delete;
    ~TextureLoad();
    void swap(TextureLoad &other);
};

void texture_loader_ask(TextureRequest &&request);
/* The next one done, if any. */
bool texture_loader_take(TextureLoad &load);
/* Asked for and not taken yet; any thread. */
uint32_t texture_loader_pending();
/* Those not begun are dropped. */
void texture_loader_forget();
