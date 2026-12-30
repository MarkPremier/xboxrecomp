/* nv2a_gfx_occlusion.h -- the bookkeeping of the Direct3D 12 and Vulkan
 * backends' occlusion counters (Context::occlusion_begin): which query slot
 * a counter has, and when its answer may be read. The backend records the
 * queries themselves, inside its draw calls. */
#pragma once

#include <cstdint>
#include <deque>
#include <vector>

namespace gfx {

class OcclusionSlots {
public:
    static constexpr uint32_t kSlots = 4096;   /* counters not yet freed */

    /* A counter for the next draw recorded; 0: none left. */
    uint32_t arm()
    {
        if (slots_.empty()) {
            slots_.resize(kSlots);
            for (uint32_t slot = 0; slot < kSlots; slot++) free_.push_back(slot);
        }
        disarm();
        if (free_.empty()) return 0;
        uint32_t slot = free_.front();
        free_.pop_front();
        slots_[slot] = {State::Armed, 0};
        armed_ = slot + 1;
        return armed_;
    }

    /* A draw is about to be recorded: whether it is to be counted, in `slot`. */
    bool take(uint32_t &slot)
    {
        if (!armed_) return false;
        slot = armed_ - 1;
        armed_ = 0;
        return true;
    }

    /* Its query has been ended, in submission `serial`. */
    void recorded(uint32_t slot, uint64_t serial) { slots_[slot] = {State::Counted, serial}; }

    /* No draw came for the armed counter (it was left out). */
    void end(uint32_t id) { if (id && id == armed_) disarm(); }

    enum class Answer { Waiting, Unknown, Ready };
    Answer answer(uint32_t id, uint64_t completed) const
    {
        if (!id || id > slots_.size()) return Answer::Unknown;
        const Slot &slot = slots_[id - 1];
        if (slot.state != State::Counted) return slot.state == State::Armed ? Answer::Waiting : Answer::Unknown;
        return completed >= slot.serial ? Answer::Ready : Answer::Waiting;
    }

    /* False if the counter never had a query. `serial` is the last submission
     * using it. */
    bool counted(uint32_t id, uint64_t &serial) const
    {
        if (!id || id > slots_.size() || slots_[id - 1].state != State::Counted) return false;
        serial = slots_[id - 1].serial;
        return true;
    }

    /* The slot may be used again: the GPU is done with it. */
    void release(uint32_t id)
    {
        if (!id || id > slots_.size() || slots_[id - 1].state == State::Free) return;
        if (armed_ == id) armed_ = 0;
        slots_[id - 1] = {};
        free_.push_back(id - 1);
    }

private:
    enum class State : uint8_t { Free, Armed, Counted, Missed };
    struct Slot {
        State state = State::Free;
        uint64_t serial = 0;
    };
    void disarm()
    {
        if (armed_) slots_[armed_ - 1].state = State::Missed;
        armed_ = 0;
    }

    std::vector<Slot> slots_;
    std::deque<uint32_t> free_;
    uint32_t armed_ = 0;
};

/* Counters freed before the GPU was done with them (a report given up on). */
class OcclusionRetired {
public:
    void push(uint32_t id, uint64_t serial) { waiting_.push_back({id, serial}); }
    template <class Release> void collect(uint64_t completed, const Release &release)
    {
        while (!waiting_.empty() && waiting_.front().serial <= completed) {
            release(waiting_.front().id);
            waiting_.pop_front();
        }
    }
private:
    struct Entry { uint32_t id; uint64_t serial; };
    std::deque<Entry> waiting_;
};

}  /* namespace gfx */
