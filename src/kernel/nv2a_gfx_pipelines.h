/* nv2a_gfx_pipelines.h -- pipelines made before a draw needs them.
 *
 * Shared by the Direct3D 12 and Vulkan backends. A new pipeline costs the
 * driver a compile, so the backends make a game draw's on worker threads and
 * leave the draw out until it is there: something new to the screen appeared
 * a few frames late, in every run, as nothing remembered which pipelines a
 * game uses (hundreds of draws at each level's start in Turok Evolution).
 *
 * PipelineNotes remembers. Each pipeline a run uses is noted, by what is in
 * its shaders and state, in <shader cache>\<executable>.<backend>.pipelines;
 * the next run makes it as soon as the last of its shaders is created, which
 * the renderer's shader preloading does at the start. Records are fixed in
 * size and checksummed: a damaged or older one is passed over.
 * RECOMP_PIPELINE_PRELOAD=0: none are made ahead (still noted).
 * RECOMP_SHADER_ASYNC=0 (the renderer's own switch for shaders): a draw makes
 * its pipeline and waits for it, so none is left out. */
#ifndef NV2A_GFX_PIPELINES_H
#define NV2A_GFX_PIPELINES_H

#include "nv2a_gfx.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifdef _WIN32
#include <windows.h>
#else
#include "nv2a_gpu_native.h"
#endif
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace gfx {

/* Whether a game draw may be left out while its pipeline is made. */
inline bool pipelines_in_background()
{
    static const bool enabled = [] {
        const char *setting = std::getenv("RECOMP_SHADER_ASYNC");
        return !(setting && *setting == '0');
    }();
    return enabled;
}

/* Threads for compiling shaders, and as many again for pipelines: most of a
 * large processor (6 of 16 threads), one of a small one. Three at most, as it
 * was, left a level's new shaders queueing behind one another for seconds. */
inline unsigned compile_threads()
{
    return std::clamp(std::thread::hardware_concurrency() * 3 / 8, 1u, 6u);
}

/* RECOMP_STAND_IN=0: a draw whose own pixel shader is not compiled yet is left
 * out until it is, rather than drawn with the generic one. */
inline bool stand_ins_made()
{
    static const bool made = [] {
        const char *setting = std::getenv("RECOMP_STAND_IN");
        return !(setting && *setting == '0');
    }();
    return made;
}

/* DIAG RECOMP_PIPELINE_REFUSE=1: as if the driver would make none of the game
 * draws' own pipelines, so each is drawn with the generic shader's. */
inline bool pipelines_refused_for_test()
{
    static const bool refused = [] {
        const char *setting = std::getenv("RECOMP_PIPELINE_REFUSE");
        return setting && *setting && *setting != '0';
    }();
    return refused;
}

inline void report_replaced(const char *log)
{
    static std::atomic<int> shown{0};
    if (shown++ < 20) std::fprintf(stderr, "[%s] a pipeline was refused: drawn with the generic shader instead\n", log);
}

/* When a pipeline is made. Wanted: a draw waits for it. StandIn: likewise,
 * but it is the slow one for a draw whose own shader is still compiling
 * (Context::set_stand_in), so any other goes first. Ahead: no draw waits; made last,
 * at a lower priority. */
enum class PipelineTurn { Wanted, StandIn, Ahead };

/* Job: `hash`, and make(). */
template <class Job> class PipelineThreads {
public:
    /* False when that pipeline is in hand already. */
    bool add(std::unique_ptr<Job> job, PipelineTurn turn)
    {
        {
            std::lock_guard<std::mutex> hold(lock_);
            if (!in_hand_.insert(job->hash).second) return false;
            if (!started_) {
                started_ = true;
                for (unsigned i = 0, count = compile_threads(); i < count; i++) std::thread([this] { run(); }).detach();
            }
            (turn == PipelineTurn::Ahead ? ahead_ : turn == PipelineTurn::StandIn ? stand_ins_ : wanted_).push_back(std::move(job));
        }
        wake_.notify_one();
        return true;
    }
    /* A draw wants this one: whether it is in hand, and if so sooner. */
    bool want(uint64_t hash)
    {
        std::lock_guard<std::mutex> hold(lock_);
        if (!in_hand_.count(hash)) return false;
        auto found = std::find_if(ahead_.begin(), ahead_.end(), [&](const std::unique_ptr<Job> &job) { return job->hash == hash; });
        if (found != ahead_.end()) {
            wanted_.push_back(std::move(*found));
            ahead_.erase(found);
        }
        return true;
    }
    /* Those made since the last call. */
    void take(std::vector<std::unique_ptr<Job>> &out)
    {
        if (!done_count_.load(std::memory_order_acquire)) return;
        std::lock_guard<std::mutex> hold(lock_);
        for (auto &job : done_) {
            in_hand_.erase(job->hash);
            out.push_back(std::move(job));
        }
        done_.clear();
        done_count_.store(0, std::memory_order_release);
    }
private:
    void run()
    {
        for (;;) {
            std::unique_ptr<Job> job;
            bool ahead;
            {
                std::unique_lock<std::mutex> hold(lock_);
                wake_.wait(hold, [this] { return !wanted_.empty() || !stand_ins_.empty() || !ahead_.empty(); });
                ahead = wanted_.empty() && stand_ins_.empty();
                auto &queue = ahead ? ahead_ : wanted_.empty() ? stand_ins_ : wanted_;
                job = std::move(queue.front());
                queue.pop_front();
            }
            if (ahead) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            job->make();
            if (ahead) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
            std::lock_guard<std::mutex> hold(lock_);
            done_.push_back(std::move(job));
            done_count_.store(done_.size(), std::memory_order_release);
        }
    }
    std::mutex lock_;
    std::condition_variable wake_;
    bool started_ = false;
    std::deque<std::unique_ptr<Job>> wanted_, stand_ins_, ahead_;
    std::unordered_set<uint64_t> in_hand_;
    std::vector<std::unique_ptr<Job>> done_;
    std::atomic<size_t> done_count_{0};
};

/* Record: plain data, all of it set (padding too), with `key.input`,
 * `key.pixel` and `key.geometry` -- what its shaders hold, 0 for none -- and
 * `hash`, of the key. */
template <class Record, class Input, class Shader> class PipelineNotes {
public:
    using Make = std::function<void(const Record &, const Ref<Input> &, const Ref<Shader> &, const Ref<Shader> &)>;
    static constexpr size_t kKept = 4096, kAhead = 1024;

    PipelineNotes() = default;
    PipelineNotes(const PipelineNotes &) = delete;
    ~PipelineNotes() { if (file_) std::fclose(file_); }

    /* Before any shader is created. `make` is called on the thread that
     * creates a pipeline's last shader. */
    void open(const wchar_t *directory, const wchar_t *backend, const char *log, Make make)
    {
        if (!directory || !*directory) return;
        wchar_t module[MAX_PATH];
        DWORD length = GetModuleFileNameW(nullptr, module, MAX_PATH);
        if (!length || length >= MAX_PATH) return;
        std::wstring name(module, length);
        name.erase(0, name.find_last_of(L"\\/") + 1);
        size_t dot = name.find_last_of(L'.');
        if (dot != std::wstring::npos) name.erase(dot);
        path_ = std::wstring(directory) + L"\\" + name + L"." + backend + L".pipelines";
        make_ = std::move(make);

        std::vector<Filed> all, kept;
        if (FILE *file = _wfopen(path_.c_str(), L"rb")) {
            Filed one;
            while (std::fread(&one, sizeof one, 1, file) == 1) if (good(one)) all.push_back(one);
            std::fclose(file);
        }
        /* Each once, where it was last noted. */
        std::unordered_set<uint64_t> seen;
        for (size_t i = all.size(); i-- > 0 && kept.size() < kKept;)
            if (seen.insert(all[i].record.hash).second) kept.push_back(all[i]);
        std::reverse(kept.begin(), kept.end());
        if (kept.size() < all.size()) rewrite(kept);

        const char *setting = std::getenv("RECOMP_PIPELINE_PRELOAD");
        if (setting && *setting == '0') return;
        for (size_t i = kept.size(); i-- > 0 && records_.size() < kAhead;) {
            const Record &r = kept[i].record;
            uint32_t index = (uint32_t)records_.size(), missing = 0;
            for (uint64_t part : {r.key.input, r.key.pixel, r.key.geometry})
                if (part) { wanted_[part].push_back(index); missing++; }
            if (!missing) continue;
            records_.push_back({r, missing});
        }
        if (!records_.empty())
            std::fprintf(stderr, "[%s] %zu pipelines noted by earlier runs, made as their shaders load\n", log, records_.size());
    }

    void note(const Record &record)
    {
        if (path_.empty()) return;
        std::lock_guard<std::mutex> hold(lock_);
        if (!file_) file_ = _wfopen(path_.c_str(), L"ab");
        if (!file_) return;
        Filed one;
        std::memset(&one, 0, sizeof one);
        one.magic = kMagic;
        one.size = sizeof one;
        std::memcpy(&one.record, &record, sizeof record);
        one.check = check_of(one.record);
        std::fwrite(&one, sizeof one, 1, file_);
        std::fflush(file_);
    }

    void arrived(uint64_t content, const Ref<Input> &input) { arrived(content, input, inputs_); }
    void arrived(uint64_t content, const Ref<Shader> &shader) { arrived(content, shader, shaders_); }

private:
    struct Filed { uint32_t magic, size; uint64_t check; Record record; };
    struct Awaiting { Record record; uint32_t missing; };
    static constexpr uint32_t kMagic = 0x314C5050u;   /* PPL1 */

    static uint64_t check_of(const Record &record)
    {
        const uint8_t *bytes = (const uint8_t *)&record;
        uint64_t hash = 0xCBF29CE484222325ull;
        for (size_t i = 0; i < sizeof record; i++) hash = (hash ^ bytes[i]) * 0x100000001B3ull;
        return hash;
    }
    static bool good(const Filed &one)
    {
        return one.magic == kMagic && one.size == sizeof one && one.check == check_of(one.record);
    }
    void rewrite(const std::vector<Filed> &kept)
    {
        std::wstring temporary = path_ + L".tmp";
        FILE *file = _wfopen(temporary.c_str(), L"wb");
        if (!file) return;
        bool complete = kept.empty() || std::fwrite(kept.data(), sizeof(Filed), kept.size(), file) == kept.size();
        complete = std::fclose(file) == 0 && complete;
        if (!complete || !MoveFileExW(temporary.c_str(), path_.c_str(), MOVEFILE_REPLACE_EXISTING)) DeleteFileW(temporary.c_str());
    }
    template <class Object> static Ref<Object> held(const std::unordered_map<uint64_t, Ref<Object>> &from, uint64_t content)
    {
        auto found = from.find(content);
        return found == from.end() ? Ref<Object>() : found->second;
    }
    template <class Object>
    void arrived(uint64_t content, const Ref<Object> &object, std::unordered_map<uint64_t, Ref<Object>> &into)
    {
        struct Ready { Record record; Ref<Input> input; Ref<Shader> pixel, geometry; };
        std::vector<Ready> ready;
        {
            std::lock_guard<std::mutex> hold(lock_);
            auto wanted = wanted_.find(content);
            if (wanted == wanted_.end() || !into.emplace(content, object).second) return;
            for (uint32_t index : wanted->second) {
                Awaiting &one = records_[index];
                if (--one.missing) continue;
                ready.push_back({one.record, held(inputs_, one.record.key.input), held(shaders_, one.record.key.pixel),
                                 held(shaders_, one.record.key.geometry)});
            }
        }
        for (const Ready &one : ready) make_(one.record, one.input, one.pixel, one.geometry);
    }

    std::mutex lock_;
    std::wstring path_;
    FILE *file_ = nullptr;
    Make make_;
    std::vector<Awaiting> records_;
    std::unordered_map<uint64_t, std::vector<uint32_t>> wanted_;   /* by what a shader holds: who waits for it */
    std::unordered_map<uint64_t, Ref<Input>> inputs_;              /* those that came */
    std::unordered_map<uint64_t, Ref<Shader>> shaders_;
};

}  /* namespace gfx */

#endif
