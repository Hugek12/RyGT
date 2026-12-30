// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later
// DIAG-SGT-531: where a race's picture spends its time in GT7's own threads and on its way to the card. The turns of slow_turns.h slow one
// part of the renderer after the other; on 30 December they explained some 0.6 of the pace. The rest lies before the command thread: GT7's
// update, its render thread, and what that waits for. In a build with RYGT_SLOW_TURNS a line for each turn goes to stderr every ten
// seconds, times in ms a picture. In any other build nothing of this is there.
#pragma once
#include "video_core/amdgpu/slow_turns.h"
#ifdef RYGT_SLOW_TURNS
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <deque>
#include <mutex>
#include <intrin.h>
#include <windows.h>
#include "common/types.h"

namespace AmdGpu::PictureClock {

using Clock = std::chrono::steady_clock;
enum Span : u32 {
    Updates,      ///< GT7's update works
    UpdateBusy,   ///< of that, on a core
    UpdateLate,   ///< (a count) not done when the refresh came
    Held,         ///< a refresh held back to keep the pictures apart (EvenPace)
    WaitsUpdate,  ///< the render thread has asked for the next packet
    WaitsCard,    ///< and for the memory of the picture before the last one
    Builds,       ///< the rest of its time
    BuildBusy,    ///< of that, on a core
    ToSubmit,     ///< from the packet taken until the built picture is handed in
    ToDecoded,    ///< until the command thread is at its end
    ToDone,       ///< until the card is done with it
    SpanCount
};
inline std::array<std::array<std::atomic<u64>, SpanCount>, SlowTurns::Count> g_sums{}; ///< ns, by turn
inline std::array<std::atomic<u64>, SlowTurns::Count> g_pictures{};

inline u32 Turn() noexcept { return SlowTurns::g_stage.load(std::memory_order_relaxed); }
inline void Add(Span span, u64 amount) noexcept { g_sums[Turn()][span].fetch_add(amount, std::memory_order_relaxed); }
inline void Add(Span span, Clock::duration time) noexcept {
    if (time > Clock::duration{} && time < std::chrono::milliseconds{200}) Add(span, u64(std::chrono::duration_cast<std::chrono::nanoseconds>(time).count()));
}

/// A stretch of one thread: how long, and how much of it on a core.
struct Stretch {
    Clock::time_point from{};
    u64 ticks{}, cycles{};
    void Begin() noexcept {
        from = Clock::now(), ticks = __rdtsc();
        QueryThreadCycleTime(GetCurrentThread(), &cycles);
    }
    void End(Span span, Span busy, Clock::duration less = {}) const noexcept {
        if (from == Clock::time_point{}) return;
        u64 now = 0;
        QueryThreadCycleTime(GetCurrentThread(), &now);
        const Clock::duration whole = Clock::now() - from;
        const u64 passed = __rdtsc() - ticks;
        Add(span, whole - less);
        if (passed != 0 && whole < std::chrono::milliseconds{200}) {
            const double share = std::min(double(now - cycles) / double(passed), 1.0);
            Add(busy, u64(double(std::chrono::duration_cast<std::chrono::nanoseconds>(whole).count()) * share));
        }
    }
};

// The update thread.
inline Stretch g_update{};
inline void UpdateBegins() noexcept { g_update.Begin(); }
inline void UpdateDone(bool in_time) noexcept {
    g_update.End(Updates, UpdateBusy);
    if (!in_time) Add(UpdateLate, 1);
}

// The pictures on their way: when the render thread took the packet, when it was handed in, when it was decoded.
struct Way {
    Clock::time_point taken{}, handed{}, decoded{};
};
inline std::mutex g_way_mutex;
inline std::deque<Way> g_building, g_decoding, g_drawing;

// The render thread.
inline Stretch g_build{};
inline Clock::time_point g_asked{};
inline Clock::duration g_waited{};
inline void RenderAsks() noexcept {
    g_build.End(Builds, BuildBusy, g_waited);
    g_build = {}, g_waited = {};
    g_asked = Clock::now();
}
inline void RenderTakes(bool race) {
    if (!race) return;
    Add(WaitsUpdate, Clock::now() - g_asked);
    g_pictures[Turn()].fetch_add(1, std::memory_order_relaxed);
    g_build.Begin();
    std::scoped_lock lock{g_way_mutex};
    if (g_building.size() > 4) g_building.clear();
    g_building.push_back({.taken = Clock::now()});
}
inline void RenderWaited(Clock::duration time) noexcept {
    g_waited += time;
    Add(WaitsCard, time);
}

/// The submit thread has a built picture; `early`: its end is told before the card is there, so its way can be followed.
inline void Submitted(bool early) {
    std::scoped_lock lock{g_way_mutex};
    if (g_building.empty()) return;
    Way way = g_building.front();
    g_building.pop_front();
    if (!early) return g_decoding.clear(), g_drawing.clear();
    way.handed = Clock::now();
    Add(ToSubmit, way.handed - way.taken);
    g_decoding.push_back(way);
}
inline void Decoded() {
    std::scoped_lock lock{g_way_mutex};
    if (g_decoding.empty()) return;
    Way way = g_decoding.front();
    g_decoding.pop_front();
    way.decoded = Clock::now();
    Add(ToDecoded, way.decoded - way.handed);
    g_drawing.push_back(way);
}
inline void CardDone() {
    std::scoped_lock lock{g_way_mutex};
    if (g_drawing.empty()) return;
    Add(ToDone, Clock::now() - g_drawing.front().decoded);
    g_drawing.pop_front();
}

/// The refresh's thread, once a picture.
inline void Tell() {
    static Clock::time_point told = Clock::now();
    if (const auto now = Clock::now(); now - told < std::chrono::seconds{10}) return;
    else told = now;
    for (u32 turn = 0; turn < SlowTurns::Count; ++turn) {
        const u64 pictures = g_pictures[turn].exchange(0);
        std::array<double, SpanCount> ms{};
        for (u32 i = 0; i < SpanCount; ++i) ms[i] = double(g_sums[turn][i].exchange(0)) / 1e6 / double(std::max<u64>(pictures, 1));
        if (pictures < 32) continue;
        std::fprintf(stderr, "[clock] %s: %llu pictures; update %.2f (%.2f on a core), late %.0f %%; held back %.2f; render thread builds %.2f (%.2f on a core), waits for the update %.2f, for the card %.2f; "
                             "a picture's way: handed in after %.2f, decoded after %.2f more, drawn after %.2f more\n",
                     SlowTurns::Names[turn], (unsigned long long)pictures, ms[Updates], ms[UpdateBusy], ms[UpdateLate] * 1e8, ms[Held], ms[Builds], ms[BuildBusy], ms[WaitsUpdate], ms[WaitsCard], ms[ToSubmit],
                     ms[ToDecoded], ms[ToDone]);
    }
}

} // namespace AmdGpu::PictureClock
#define PICTURE_CLOCK(...) ::AmdGpu::PictureClock::__VA_ARGS__
#else
#define PICTURE_CLOCK(...) ((void)0)
#endif