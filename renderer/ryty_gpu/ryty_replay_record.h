// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// DIAG-SGT-522 (SHADGT_OFFLINE_RECORDER): one picture of the running game is recorded for ryty-replay. These are the places the
// renderer tells it from. Without the CMake option RYGT_REPLAY each of them is nothing. With it each is one call and no branch.

#pragma once

#ifdef RYGT_REPLAY

#include <filesystem>

#include "common/types.h"

namespace AmdGpu {
struct PM4CmdWaitRegMem;
}

namespace Vulkan::ReplayRecord {

/// The key: the window's thread, or ryty-replay's test. False: nothing will be recorded. More than one picture is a series: at most so
/// many, of the later ones what differs from the one before; it ends 100 pictures after a pause has ended, or when asked again.
bool Ask(u32 most = 1) noexcept;

/// The game's calls, under gnmdriver's lock (a flip: any thread).
[[gnu::noinline]] void Submit(u32 count, const u32* const* draws, const u32* draw_bytes, const u32* const* constants,
                              const u32* constant_bytes) noexcept;
[[gnu::noinline]] void DingDong(u32 queue, VAddr ring, u32 ring_words, u32 from, u32 to) noexcept;
[[gnu::noinline]] void SubmitDone(const u32* next_offsets) noexcept; ///< pictures begin and end here
[[gnu::noinline]] void Flip(s32 index, s32 mode, s64 argument) noexcept;
/// What a replay of a single picture cannot do has happened: this picture is not taken.
[[gnu::noinline]] void Refuse(const char* why) noexcept;

/// The decoder's, on the command thread.
[[gnu::noinline]] void Label(u32 queue, VAddr address, const u8* value, u64 size) noexcept;
[[gnu::noinline]] void CommandBuffer(u32 queue, const u32* words, u64 count, bool nested, bool constants = false) noexcept;
[[gnu::noinline]] void Rewind(u32 queue, const u32* packet, u64 count, bool waited) noexcept;
[[gnu::noinline]] void Wait(u32 queue, const AmdGpu::PM4CmdWaitRegMem& wait) noexcept;
[[gnu::noinline]] void Decoded(u32 queue) noexcept;

/// How many of the four above each queue has come to since it was last set back, also when nothing is recorded: a replay writes what the
/// game wrote only once each queue is as far as it was in the game then.
u64 Progress(u32 queue) noexcept;
void ResetProgress() noexcept;

/// A series at full speed (ryty-replay --flight). While it is played carefully, each page of the game's memory notes the last
/// submission that used it. Then nothing is waited for but, before a page is written, that the card is through with that one.
namespace Flight {
void NoteFrom(u32 submission) noexcept; ///< what is used from now on is this one's; 0: nothing is noted
enum class By { Reader, Writer, Label };
void Used(VAddr address, u64 size, By by = By::Reader) noexcept;
struct Use {
    u32 card, made; ///< the submission the card, or only the recorder, has to be through with
    u32 bits;       ///< the card's was of 1 << so many bytes
    u32 label;      ///< and that wrote a label into a block: the card has to be through with it only if a queue waits for such a one (Waited)
};
Use LastUse(VAddr address, u64 size) noexcept;
/// GT7's jobs take small blocks from here and give them back when they are done. While it was recorded each was done before the next
/// began, so all took the same block, and here each would wait for the one before. So what is read there is copied when it is
/// recorded, and (`flies`) the labels there are not written, unless a queue has waited for one at that place.
void Blocks(VAddr begin, VAddr end, bool flies) noexcept;
bool CopiesBlock(VAddr address, u64 size) noexcept;
bool LeavesLabelOut(VAddr address) noexcept;
void NoteWaited(VAddr address) noexcept;
bool Waited(VAddr address, u64 size) noexcept;
/// Once each queue's count (Progress) has come so far, the recorder tells when the card is through with all until there. In order.
void Expect(u32 submission, const u64* progress);
u32 Through() noexcept; ///< the last one the card is through with
u32 Made() noexcept;    ///< and the recorder
} // namespace Flight

/// Saves the game's memory (and the card's pictures) into the folder while everything stands still.
/// `number`: see RytyReplay::Share.
inline bool (*save_memory)(const std::filesystem::path& folder, u32 number) = nullptr;

} // namespace Vulkan::ReplayRecord

namespace Vulkan::ReplayTest {
/// ryty-replay study --lose n: every n-th draw a helper records is left out, a fault its comparison has to find.
[[gnu::noinline]] bool LosesDraw() noexcept;
/// ryty-replay study --delay seed: some of the calls wait up to 0.2 ms, others each time and with each seed.
[[gnu::noinline]] void Delay(u32 place) noexcept;
} // namespace Vulkan::ReplayTest

#define RYTY_JOURNAL(...) ::Vulkan::ReplayRecord::__VA_ARGS__
#define RYTY_DELAY(place) ::Vulkan::ReplayTest::Delay(place)
#else
#define RYTY_DELAY(place) ((void)0)
#define RYTY_JOURNAL(...) ((void)0)
#endif
