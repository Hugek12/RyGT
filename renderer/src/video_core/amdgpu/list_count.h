// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later
// DIAG-SGT-522 (replay builds, RYTY_REPLAY_LISTS=1): whether the game's command lists could be decoded by several threads: what a
// draw goes by that was not written in its own list, but in one before.
#pragma once
#if defined(RYGT_REPLAY) && !defined(RYGT_REPLAY_TRAIN)
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <set>
#include <vector>
#include "common/types.h"
#include "video_core/amdgpu/regs.h"

namespace AmdGpu::ListCount {
inline std::vector<u32> g_of;   ///< by register: the list that wrote it last; empty: off
inline u32 g_now = 0, g_next = 0;
struct List {
    u32 draws = 0, words = 0;
    std::set<u32> inherits;
};
struct Reg {
    u32 lists = 0;
    std::set<u32> values;
};
inline std::map<u32, List> g_open;
inline std::map<u32, Reg> g_regs;
inline std::vector<std::array<u32, 3>> g_done; ///< draws, words, registers from elsewhere

inline bool On() {
    static const bool on = [] {
        const char* const env = std::getenv("RYTY_REPLAY_LISTS");
        if (!env || *env != '1') return false;
        g_of.assign(Regs::NumRegs, 0);
        return true;
    }();
    return on;
}
inline void Wrote(u32 first, u32 count) {
    if (!g_of.empty()) std::fill_n(g_of.begin() + first, std::min<size_t>(count, g_of.size() - first), g_now);
}
/// A list begins; what stood there before is given back at its end.
inline u32 Begin(u32 words) {
    if (!On()) return 0;
    const u32 outer = g_now;
    g_now = ++g_next;
    g_open[g_now].words = words;
    return outer;
}
inline void End(u32 outer) {
    if (g_of.empty()) return;
    if (const auto it = g_open.find(g_now); it != g_open.end()) {
        if (it->second.draws != 0) g_done.push_back({it->second.draws, it->second.words, u32(it->second.inherits.size())});
        g_open.erase(it);
    }
    g_now = outer;
}
inline void Draw(const Regs& regs) {
    if (g_of.empty()) return;
    static const std::vector<u32> wanted = [] { // the context, the programs of the two stages, the draw's own few
        std::vector<u32> list;
        const auto add = [&](size_t offset, size_t size) { for (size_t r = offset / 4; r < (offset + size) / 4; ++r) list.push_back(u32(r)); };
        add(offsetof(Regs, ps_program), sizeof(Regs::ps_program));
        add(offsetof(Regs, vs_program), sizeof(Regs::vs_program));
        for (u32 r = 0xA000; r < 0xA400; ++r) list.push_back(r);
        add(offsetof(Regs, primitive_type), 4);
        return list;
    }();
    List& list = g_open[g_now];
    ++list.draws;
    for (const u32 r : wanted) {
        if (g_of[r] == g_now || !list.inherits.insert(r).second) continue;
        auto& reg = g_regs[r];
        ++reg.lists;
        if (reg.values.size() < 200) reg.values.insert(regs.reg_array[r]);
    }
}
inline void Tell(u64 frame) {
    if (g_of.empty() || frame % 16 != 0 || g_done.empty()) return;
    auto done = g_done;
    std::ranges::sort(done, std::greater{});
    u64 draws = 0;
    for (const auto& l : done) draws += l[0];
    const double f = double(std::max<u64>(frame, 1));
    std::fprintf(stderr, "[lists] frame %llu: %.1f lists with draws a frame, %.0f draws; the longest (draws, words, registers from elsewhere):", (unsigned long long)frame, done.size() / f, draws / f);
    for (size_t i = 0; i < done.size() && i < 12 * size_t(f); i += std::max<size_t>(1, size_t(f))) std::fprintf(stderr, " (%u %u %u)", done[i][0], done[i][1], done[i][2]);
    u32 fixed = 0, several = 0;
    std::vector<std::pair<u32, u32>> moving;
    for (const auto& [r, reg] : g_regs) reg.values.size() == 1 ? ++fixed : ++several, reg.values.size() > 1 ? moving.push_back({reg.lists, r}) : void();
    std::ranges::sort(moving, std::greater{});
    std::fprintf(stderr, "; registers from elsewhere: always the same value %u, several values %u:", fixed, several);
    for (size_t i = 0; i < moving.size() && i < 60; ++i) std::fprintf(stderr, " %x(%u lists, %zu)", moving[i].second, moving[i].first, g_regs[moving[i].second].values.size());
    std::fprintf(stderr, "\n");
}
} // namespace AmdGpu::ListCount
#define LIST_COUNT(...) ::AmdGpu::ListCount::__VA_ARGS__
#else
#define LIST_COUNT(...) ((void)0)
#endif