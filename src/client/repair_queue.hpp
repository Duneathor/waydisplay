#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace waydisplay {

/* Indexed min-heap, protected by retx_mutex. One deadline per base tile.
 * A new generation can move a deadline in either direction. Removing a
 * completed tile immediately bounds storage even when every UDP tile wins
 * the race against the next summary promotion pass. */
class ClientRepairQueue {
  public:
    ClientRepairQueue() = default;
    explicit ClientRepairQueue(uint16_t tiles) : positions_(tiles, UINT16_MAX), deadlines_(tiles) {}

    size_t tile_count() const {
        return positions_.size();
    }
    size_t size() const {
        return heap_.size();
    }
    bool empty() const {
        return heap_.empty();
    }
    uint16_t front() const {
        return heap_.front();
    }
    uint64_t next_ns() const {
        return empty() ? UINT64_MAX : deadlines_[front()];
    }

    void clear() {
        for (uint16_t id : heap_)
        {
            positions_[id] = UINT16_MAX;
        }
        heap_.clear();
    }

    bool schedule(uint16_t id, uint64_t due_ns) {
        if (id >= tile_count()) [[unlikely]]
        {
            return false;
        }
        if (positions_[id] == UINT16_MAX)
        {
            heap_.push_back(id);
            positions_[id] = static_cast<uint16_t>(heap_.size() - 1);
        }
        deadlines_[id] = due_ns;
        restore(positions_[id]);
        return true;
    }

    bool remove(uint16_t id) {
        if (id >= tile_count()) [[unlikely]]
        {
            return false;
        }
        const size_t index = positions_[id];
        if (index != UINT16_MAX)
        {
            swap_at(index, heap_.size() - 1);
            heap_.pop_back();
            positions_[id] = UINT16_MAX;
            if (index < heap_.size())
            {
                restore(index);
            }
        }
        return true;
    }

  private:
    bool earlier(size_t a, size_t b) const {
        return deadlines_[heap_[a]] < deadlines_[heap_[b]];
    }

    void swap_at(size_t a, size_t b) {
        std::swap(positions_[heap_[a]], positions_[heap_[b]]);
        std::swap(heap_[a], heap_[b]);
    }

    void restore(size_t index) {
        while (index && earlier(index, (index - 1) / 2))
        {
            swap_at(index, (index - 1) / 2);
            index = (index - 1) / 2;
        }
        while (2 * index + 1 < heap_.size())
        {
            size_t child = 2 * index + 1;
            if (child + 1 < heap_.size() && earlier(child + 1, child))
            {
                ++child;
            }
            if (!earlier(child, index))
            {
                break;
            }
            swap_at(index, child);
            index = child;
        }
    }

    std::vector<uint16_t> heap_;
    std::vector<uint16_t> positions_;
    std::vector<uint64_t> deadlines_;
};

} // namespace waydisplay
