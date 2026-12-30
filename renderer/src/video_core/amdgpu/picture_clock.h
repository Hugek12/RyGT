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
#include <cstdlib>
#include <mutex>
#include <string>
#include <vector>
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

// The answers GT7's jobs get from the card's compute queues while they build a picture, by queue: from the call to the command thread, from
// there to the recorder, from there until the label is written. While the event Local\\RytyAnswersLog exists each one is noted, and written to
// RYTY_ANSWERS_LOG=<path><number>.bin when it is gone: that is for a recording of thread switches beside it.
struct Answer {
    Clock::time_point rung{}, decoded{}, recorded{};
    u32 queue{}, lane{};
};
struct Noted {
    s64 rung, decoded, recorded, told; ///< ns of the steady clock
    u32 queue, lane, thread, turn;
};
struct AnswerSum {
    std::atomic<u64> count{}, to_decoder{}, to_recorder{}, to_told{};
};
inline std::array<std::array<AnswerSum, 16>, SlowTurns::Count> g_answer_sums{};
inline std::array<Answer, 8192> g_answers{};
inline std::atomic<u64> g_answer_number{};
inline std::mutex g_rung_mutex, g_noted_mutex;
inline std::array<std::deque<Clock::time_point>, 64> g_rung{};
inline std::array<Clock::time_point, 64> g_rung_now{}; ///< (command thread) of the call being decoded, by queue
inline std::atomic<bool> g_noting{};
inline std::vector<Noted> g_noted;

[[gnu::noinline]] inline void Rung(u32 queue) noexcept {
    std::scoped_lock lock{g_rung_mutex};
    g_rung[queue & 63].push_back(Clock::now());
}
[[gnu::noinline]] inline void TakesUp(u32 queue) noexcept {
    std::scoped_lock lock{g_rung_mutex};
    auto& calls = g_rung[queue & 63];
    g_rung_now[queue & 63] = calls.empty() ? Clock::time_point{} : calls.front();
    if (!calls.empty()) calls.pop_front();
}
[[gnu::noinline]] inline u64 NewAnswer(u32 queue, u32 lane) noexcept {
    const u64 number = g_answer_number.fetch_add(1, std::memory_order_relaxed) + 1;
    g_answers[number % g_answers.size()] = {.rung = g_rung_now[queue & 63], .decoded = Clock::now(), .recorded = {}, .queue = queue, .lane = lane};
    return number;
}
[[gnu::noinline]] inline void AnswerRecorded(u64 number) noexcept { g_answers[number % g_answers.size()].recorded = Clock::now(); }
[[gnu::noinline]] inline void AnswerTold(u64 number) noexcept {
    const Answer answer = g_answers[number % g_answers.size()];
    if (answer.rung == Clock::time_point{} || answer.recorded < answer.decoded) return;
    const auto now = Clock::now();
    const auto ns = [](Clock::duration time) { return u64(std::chrono::duration_cast<std::chrono::nanoseconds>(time).count()); };
    if (now - answer.rung < std::chrono::milliseconds{200}) {
        auto& sum = g_answer_sums[Turn()][answer.queue & 15];
        sum.count.fetch_add(1, std::memory_order_relaxed);
        sum.to_decoder.fetch_add(ns(answer.decoded - answer.rung), std::memory_order_relaxed);
        sum.to_recorder.fetch_add(ns(answer.recorded - answer.decoded), std::memory_order_relaxed);
        sum.to_told.fetch_add(ns(now - answer.recorded), std::memory_order_relaxed);
    }
    if (!g_noting.load(std::memory_order_relaxed)) return;
    std::scoped_lock lock{g_noted_mutex};
    g_noted.push_back({s64(ns(answer.rung.time_since_epoch())), s64(ns(answer.decoded.time_since_epoch())), s64(ns(answer.recorded.time_since_epoch())), s64(ns(now.time_since_epoch())), answer.queue, answer.lane,
                       u32(GetCurrentThreadId()), Turn()});
}
[[gnu::noinline]] inline void LookWhetherToNote() {
    static const char* const path = std::getenv("RYTY_ANSWERS_LOG");
    if (!path) return;
    const HANDLE wanted = OpenEventW(SYNCHRONIZE, FALSE, L"Local\\RytyAnswersLog");
    if (wanted) CloseHandle(wanted);
    if (g_noting.exchange(wanted != nullptr) == (wanted != nullptr) || wanted) return;
    std::vector<Noted> its;
    {
        std::scoped_lock lock{g_noted_mutex};
        its.swap(g_noted);
    }
    static u32 number = 0;
    if (std::FILE* const file = std::fopen((path + std::to_string(++number) + ".bin").c_str(), "wb")) std::fwrite(its.data(), sizeof(Noted), its.size(), file), std::fclose(file);
}

/// The refresh's thread, once a picture.
inline void Tell() {
    LookWhetherToNote();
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
        std::string answers;
        for (u32 queue = 0; queue < 16; ++queue) {
            auto& sum = g_answer_sums[turn][queue];
            const double count = double(sum.count.exchange(0)), decoder = double(sum.to_decoder.exchange(0)), recorder = double(sum.to_recorder.exchange(0)), until = double(sum.to_told.exchange(0));
            if (count < 0.4 * double(pictures)) continue;
            char text[96];
            std::snprintf(text, sizeof(text), "%s q%u %.1f: %.3f %.3f %.3f", answers.empty() ? "" : ";", queue, count / double(pictures), decoder / count / 1e6, recorder / count / 1e6, until / count / 1e6);
            answers += text;
        }
        std::fprintf(stderr, "[answers] %s:%s\n", SlowTurns::Names[turn], answers.c_str());
    }
}

} // namespace AmdGpu::PictureClock
#define PICTURE_CLOCK(...) ::AmdGpu::PictureClock::__VA_ARGS__
#else
#define PICTURE_CLOCK(...) ((void)0)
#endif