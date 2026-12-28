/* The player's texture files, read in the background (see texture_loader.h). */
#include "texture_loader.h"
#include "../d3d/d3d8_swizzle.h"
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#else
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif
#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>

/* Never destroyed: the threads still wait on them when the program ends. */
static std::mutex &lock = *new std::mutex;
static std::condition_variable &wake = *new std::condition_variable;
static std::deque<TextureRequest> &asked = *new std::deque<TextureRequest>;
static std::deque<std::unique_ptr<TextureLoad>> &done = *new std::deque<std::unique_ptr<TextureLoad>>;
static uint64_t done_bytes;
static std::atomic<uint32_t> pending{0};
/* Read and waiting for the renderer: no more than this at a time. */
static const uint64_t kWaiting = 512ull << 20;

TextureLoad::~TextureLoad() { std::free(image.data); }

void TextureLoad::swap(TextureLoad &other)
{
    std::swap(hash, other.hash); std::swap(list, other.list);
    std::swap(lod, other.lod); std::swap(image, other.image);
}

/* The title's own picture as pixels. */
static bool original_pixels(const TextureRequest &request, std::vector<uint32_t> &pixels)
{
    pixels.resize((size_t)request.width * request.height);
    if (request.format == 0x06 || request.format == 0x07) {
        if (request.original.size() < pixels.size() * 4) return false;
        xbox_unswizzle_rect(pixels.data(), request.original.data(), request.width, request.height, 4);
        return true;
    }
    return texture_image_unblock(request.format == 0x0C ? TEXTURE_IMAGE_BC1 : request.format == 0x0E ? TEXTURE_IMAGE_BC2 : TEXTURE_IMAGE_BC3,
                                 request.original.data(), request.original.size(), request.width, request.height, pixels.data()) != 0;
}

static void load_file(const TextureRequest &request, TextureLoad &load)
{
    const char *why = "it could not be read";
    std::vector<uint8_t> bytes;
    load.hash = request.hash; load.list = request.list;
    if (FILE *file = std::fopen(request.path.c_str(), "rb")) {
        std::fseek(file, 0, SEEK_END);
        long size = std::ftell(file);
        std::rewind(file);
        if (size > 0 && size < 1l << 30) {
            bytes.resize((size_t)size);
            if (std::fread(bytes.data(), 1, bytes.size(), file) != bytes.size()) bytes.clear();
        }
        std::fclose(file);
    }
    TextureImage &image = load.image;
    if (bytes.empty() || !texture_image_read(bytes.data(), bytes.size(), &image, &why)) {
        std::fprintf(stderr, "[TEXTURES] %s not used: %s\n", request.path.c_str(), why);
        std::free(image.data);
        image = TextureImage{};
        return;
    }
    load.lod = std::max(0.0f, 0.5f * std::log2((float)image.width * image.height / ((float)request.width * request.height)));
    if (image.format != TEXTURE_IMAGE_BGRA) return;
    uint32_t *pixels = (uint32_t *)image.data;
    if (request.format == 0x07) {
        for (size_t index = 0; index < image.size / 4; index++) pixels[index] |= 0xFF000000u;
    } else if (!image.has_alpha) {
        /* Saved without transparency: the title's own is kept. */
        std::vector<uint32_t> original;
        if (original_pixels(request, original) &&
                std::any_of(original.begin(), original.end(), [](uint32_t pixel) { return pixel >> 24 != 255; }))
            texture_image_take_alpha(&image, original.data(), request.width, request.height);
    }
    if (image.levels == 1) texture_image_make_levels(&image, request.levels + (uint32_t)std::lround(load.lod));
}

static void worker()
{
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#else
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 10);
#endif
    std::unique_lock<std::mutex> hold(lock);
    for (;;) {
        wake.wait(hold, [] { return !asked.empty() && done_bytes < kWaiting; });
        TextureRequest request = std::move(asked.front());
        asked.pop_front();
        hold.unlock();
        std::unique_ptr<TextureLoad> load(new TextureLoad);
        load_file(request, *load);
        hold.lock();
        done_bytes += load->image.size;
        done.push_back(std::move(load));
    }
}

void texture_loader_ask(TextureRequest &&request)
{
    static std::once_flag started;
    std::call_once(started, [] {
        unsigned threads = std::min(std::max(std::thread::hardware_concurrency() / 2, 1u), 6u);
        while (threads--) std::thread(worker).detach();
    });
    pending++;
    std::lock_guard<std::mutex> hold(lock);
    asked.push_back(std::move(request));
    wake.notify_one();
}

bool texture_loader_take(TextureLoad &load)
{
    std::unique_ptr<TextureLoad> next;
    {
        std::lock_guard<std::mutex> hold(lock);
        if (done.empty()) return false;
        next = std::move(done.front());
        done.pop_front();
        done_bytes -= next->image.size;
        wake.notify_all();
    }
    pending--;
    load.swap(*next);
    return true;
}

uint32_t texture_loader_pending() { return pending; }

void texture_loader_forget()
{
    std::lock_guard<std::mutex> hold(lock);
    pending -= (uint32_t)asked.size();
    asked.clear();
}
