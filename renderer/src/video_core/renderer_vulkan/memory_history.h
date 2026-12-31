// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <optional>

#include "common/types.h"

/// DIAG-SGT-596: what the memory log keeps of the last minute, and how it is written.
namespace Vulkan::MemoryLog {

struct Sample {
    u64 at_ms{}; ///< 0: none
    u32 game_mb{};
    u32 ram_free_mb{};
    u32 commit_left_mb{};
    u32 video_used_mb{};
    u32 video_budget_mb{}; ///< 0: the driver does not say, or not yet
    u32 video_age_ms{};
    u32 building{};
    u32 waiting{};
};

/// One thread notes; any other may look, also while it crashes: no lock and no memory of its own.
class History {
public:
    static constexpr u64 PeriodMs = 250;
    static constexpr u32 Slots = 256; // a minute and a little more

    void Note(const Sample& sample) {
        Slot& slot = slots[next++ % Slots];
        slot.at_ms.store(0, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        const auto values = Values(sample);
        for (size_t i = 0; i < values.size(); ++i) slot.values[i].store(values[i], std::memory_order_relaxed);
        slot.at_ms.store(sample.at_ms, std::memory_order_release);
    }

    /// The newest sample that was at least `age_ms` old at `now_ms`.
    std::optional<Sample> Before(u64 now_ms, u64 age_ms) const {
        std::optional<Sample> best;
        for (const Slot& slot : slots) {
            const auto sample = Read(slot);
            if (sample && sample->at_ms + age_ms <= now_ms && (!best || sample->at_ms > best->at_ms)) best = sample;
        }
        return best;
    }

    /// The least RAM free and the most builds waiting in all it holds; at_ms 0: nothing noted.
    Sample Worst() const {
        Sample worst{};
        for (const Slot& slot : slots) {
            const auto sample = Read(slot);
            if (!sample) continue;
            worst.ram_free_mb = worst.at_ms == 0 ? sample->ram_free_mb : std::min(worst.ram_free_mb, sample->ram_free_mb);
            worst.waiting = std::max(worst.waiting, sample->waiting);
            worst.at_ms = std::max(worst.at_ms, sample->at_ms);
        }
        return worst;
    }

private:
    struct Slot {
        std::atomic<u64> at_ms{};
        std::array<std::atomic<u32>, 8> values{};
    };
    static std::array<u32, 8> Values(const Sample& s) {
        return {s.game_mb, s.ram_free_mb, s.commit_left_mb, s.video_used_mb, s.video_budget_mb, s.video_age_ms, s.building, s.waiting};
    }
    static std::optional<Sample> Read(const Slot& slot) {
        const u64 at = slot.at_ms.load(std::memory_order_acquire);
        if (at == 0) return std::nullopt;
        std::array<u32, 8> v;
        for (size_t i = 0; i < v.size(); ++i) v[i] = slot.values[i].load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (slot.at_ms.load(std::memory_order_relaxed) != at) return std::nullopt; // being written
        return Sample{at, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7]};
    }

    std::array<Slot, Slots> slots{};
    u32 next{}; ///< the noting thread's
};

/// Windows is about to page or to refuse memory.
inline bool Low(const Sample& sample) {
    return sample.at_ms != 0 && (sample.ram_free_mb < 1024 || sample.commit_left_mb < 2048);
}

/// One sample as text, without allocating.
inline void Describe(const Sample& s, char* out, size_t size) {
    char video[96];
    if (s.video_budget_mb != 0) {
        std::snprintf(video, sizeof(video), "video %u of %u MB (%.1f s old)", s.video_used_mb, s.video_budget_mb, s.video_age_ms / 1000.0);
    } else {
        std::snprintf(video, sizeof(video), "video not known");
    }
    std::snprintf(out, size, "game and driver %u MB, RAM free %u MB, commit left %u MB, %s, builds %u running, %u waiting",
                  s.game_mb, s.ram_free_mb, s.commit_left_mb, video, s.building, s.waiting);
}

} // namespace Vulkan::MemoryLog
