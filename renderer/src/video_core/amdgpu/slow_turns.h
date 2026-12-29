// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later
// DIAG-SGT-531: which thread sets the pace. In a build with RYGT_SLOW_TURNS defined here, RYTY_SLOW_TURNS=<us> with one SHADGT_RECORDERS
// (3) gives one stage after the other so many us of work more a picture, 16 pictures each, and the lines of the turns say how much longer
// the pictures took for it: near all of it for the one everything waits for, nothing for one with time to spare. RYTY_SLOW_ONLY: one alone. In any other build
// nothing of this is there.
#pragma once
// #define RYGT_SLOW_TURNS
#ifdef RYGT_SLOW_TURNS
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <utility>
#include <immintrin.h>
#include "common/types.h"

namespace AmdGpu::SlowTurns {

enum Stage : u32 { None, Commands, Recorder, Helpers, Vulkan, Card, Slowed, SeenBefore = Slowed, JobsBefore, SmallBefore, Count };
inline constexpr std::array<const char*, Count> Names{"as it is", "command thread more", "main recorder more", "helpers more", "Vulkan thread more", "card more", "draws recognised as before", "jobs looked up as before", "without the small changes"};
inline std::atomic<u32> g_stage{};
inline std::atomic<u64> g_frame{}, g_ticks{}; ///< the picture being decoded; what is asked for, in ticks
inline std::array<std::atomic<u64>, Count> g_added{};
inline u32 g_quiet_turns = 0; ///< the replay's: turns of a flight so far (the decoder's)

inline u32 Asked() {
    static const u32 us = [] {
        const char* const env = std::getenv("RYTY_SLOW_TURNS");
        return env ? u32(std::strtoul(env, nullptr, 10)) : 0u;
    }();
    return us;
}
constexpr Stage OfRecorder(u32 who) noexcept { return who == 0 ? Recorder : Helpers; }
/// RYTY_SLOW_ONLY=<stage>: that one alone against the pictures as they are; 6: without PERF-SGT-533 and 534; 7: without 535; 8: without 550 and 551.
inline u32 Only() {
    static const u32 only = [] {
        const char* const env = std::getenv("RYTY_SLOW_ONLY");
        return env ? std::min(u32(std::strtoul(env, nullptr, 10)), u32(Count) - 1) : 0u;
    }();
    return only;
}
inline u32 Turns() { return Only() != 0 ? 2 : u32(Slowed); }
inline bool SeenAsBefore() { return g_stage.load(std::memory_order_relaxed) == SeenBefore; }
inline bool JobsAsBefore() { return g_stage.load(std::memory_order_relaxed) == JobsBefore; }
inline bool SmallAsBefore() { return g_stage.load(std::memory_order_relaxed) == SmallBefore; }
inline u32 StageOf(u32 arm) { return arm != 0 && Only() != 0 ? Only() : arm; }
/// `units` of the stage's work are about to be done: its share of the time, going by how many a picture has. Its own thread's.
[[gnu::noinline]] inline void Take(Stage stage, u32 units = 1) noexcept {
    struct Seen {
        u64 frame{}, units{}, frames{}; ///< over the last 16 to 32 pictures: a thread is not at a picture's end when the decoder is
    };
    static thread_local std::array<Seen, Count> seen{};
    static thread_local bool helper = false; // (they draw by the main recorder's function)
    helper |= stage == Helpers;
    if (Asked() == 0 || (helper && stage == Recorder)) return;
    Seen& s = seen[stage];
    if (const u64 frame = g_frame.load(std::memory_order_relaxed); frame != s.frame) {
        if (s.frame != 0) s.frames += frame - s.frame;
        s.frame = frame;
        if (s.frames >= 32) s.frames /= 2, s.units /= 2;
    }
    s.units += units;
    if (g_stage.load(std::memory_order_relaxed) != stage || s.frames < 8) return;
    const u64 from = __rdtsc(), more = g_ticks.load(std::memory_order_relaxed) * units * s.frames / s.units;
    while (__rdtsc() - from < more) _mm_pause();
    g_added[stage].fetch_add(__rdtsc() - from, std::memory_order_relaxed);
}
/// For the card, once a picture: true, and it gets a fill.
inline bool TakeCard() noexcept {
    static u64 last{};
    const u64 frame = g_frame.load(std::memory_order_relaxed);
    if (Asked() == 0 || g_stage.load(std::memory_order_relaxed) != Card || std::exchange(last, frame) == frame) return false;
    g_added[Card].fetch_add(1, std::memory_order_relaxed);
    return true;
}

} // namespace AmdGpu::SlowTurns
#define SLOW_TURN(...) ::AmdGpu::SlowTurns::Take(::AmdGpu::SlowTurns::__VA_ARGS__)
#else
#define SLOW_TURN(...) ((void)0)
#endif