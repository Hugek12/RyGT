// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// DIAG-SGT-522: a series at full speed (--flight). It is played carefully first: that finds out what the game's CPU has written, and when.
// That goes onto a tape, with the submission that had last used the pages. The tape is then played from the same beginning without
// reading files, comparing, or waiting for the card, but for one thing: as the game does, it writes over memory only once the card is
// through with what used it last. Included by replay_recording.inl.

struct Tape {
    enum class Do : u32 { Write, Signals, Submit, DingDong, SubmitDone, Flip, Picture };
    struct Step {
        Do what;
        u32 queue = 0;  ///< or the picture's number, or the display buffer
        u32 number = 0; ///< a submission's; of Write: the submission that must be through
        u32 size = 0;   ///< of Write: by a use of 1 << so many bytes
        u32 made = 0;   ///< of Write: the submission the recorder must be through with
        u32 label = 0;  ///< of Write: one that wrote a label into a block there
        u64 at = 0, count = 0; ///< in `words`
    };
    std::vector<Step> steps;
    std::vector<u32> words;
    std::vector<std::pair<u32, std::array<u64, 64>>> through; ///< by submission: how far the decoder was with each queue
    std::array<u64, 64> before{}; ///< in the pictures before this one
    u32 submission = 0;
    u64 next = 0; ///< where the last write ends
    bool on = false;

    u64 Keep(const void* data, u64 count) {
        const u64 at = words.size();
        const auto* const from = static_cast<const u32*>(data);
        words.insert(words.end(), from, from + count);
        return at;
    }
};
Tape g_tape;
constexpr u64 kBlocks = 0x10201e0000, kBlocksEnd = 0x1020200000; ///< (ReplayRecord::Flight::Blocks)
const Guest* g_tape_guest = nullptr;

/// Memory as the game's CPU writes it: only the words that change. `waits`: not a ring's, which the decoder alone reads.
void Put(u64 address, const void* data, u64 bytes, bool waits = true) {
    const auto* const from = static_cast<const std::uint8_t*>(data);
    const auto word = [&](u64 at) { u32 value; std::memcpy(&value, from + at, 4); return value; };
    if (!g_tape.on || (address & 3) != 0 || (bytes & 3) != 0) {
        if (g_tape.on) Fail("a write that is not of whole words");
        std::memcpy(reinterpret_cast<void*>(address), data, bytes);
        return;
    }
    for (u64 at = 0; at < bytes;) {
        if (Word(address + at) == word(at)) {
            at += 4;
            continue;
        }
        const u64 first = at;
        while (at < bytes && Word(address + at) != word(at)) at += 4;
        const u64 count = (at - first) / 4;
        std::array<u32, 4> use{}; ///< card, recorder, bits, label
        if (waits) g_tape_guest->last_use(address + first, count * 4, use.data());
        Tape::Step* const before = g_tape.steps.empty() ? nullptr : &g_tape.steps.back();
        if (before && before->what == Tape::Do::Write && before->number == use[0] && before->made == use[1] && before->label == use[3] && g_tape.next == address + first) { // it goes on
            g_tape.Keep(from + first, count);
            before->count += count;
        } else {
            const std::array<u32, 2> place{u32(address + first), u32((address + first) >> 32)};
            g_tape.steps.push_back({.what = Tape::Do::Write, .number = use[0], .size = use[2], .made = use[1], .label = use[3], .at = g_tape.Keep(place.data(), 2), .count = count});
            g_tape.Keep(from + first, count);
        }
        g_tape.next = address + at;
        for (u64 of = first; of < at; of += 4) Word(address + of) = word(of);
    }
}
void Put(u64 address, u32 value) {
    Put(address, &value, 4);
}

/// Where the renderer's threads stand: module and place in it, for llvm-symbolizer.
void TellThreads() {
    const HANDLE all = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 entry{.dwSize = sizeof(entry)};
    for (BOOL more = Thread32First(all, &entry); more; more = Thread32Next(all, &entry)) {
        if (entry.th32OwnerProcessID != GetCurrentProcessId() || entry.th32ThreadID == GetCurrentThreadId()) continue;
        const HANDLE thread = OpenThread(THREAD_ALL_ACCESS, FALSE, entry.th32ThreadID);
        PWSTR name = nullptr;
        if (!thread || FAILED(GetThreadDescription(thread, &name)) || !name || std::wstring_view{name}.find(L"shadGT:Gpu") != 0) {
            if (thread) CloseHandle(thread);
            continue;
        }
        std::array<u64, 24> places{};
        u32 count = 0;
        if (SuspendThread(thread) != DWORD(-1)) {
            alignas(16) CONTEXT context{};
            context.ContextFlags = CONTEXT_FULL;
            if (GetThreadContext(thread, &context)) {
                while (context.Rip != 0 && count < places.size()) {
                    places[count++] = context.Rip;
                    DWORD64 base = 0;
                    if (auto* const function = RtlLookupFunctionEntry(context.Rip, &base, nullptr)) {
                        void* data = nullptr;
                        DWORD64 frame = 0;
                        RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, context.Rip, function, &context, &data, &frame, nullptr);
                    } else {
                        context.Rip = *reinterpret_cast<const DWORD64*>(context.Rsp), context.Rsp += 8;
                    }
                }
            }
            ResumeThread(thread);
        }
        std::printf("thread %ls:", name);
        for (u32 i = 0; i < count; ++i) {
            HMODULE module = nullptr;
            std::array<wchar_t, MAX_PATH> file{};
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<const wchar_t*>(places[i]), &module);
            GetModuleFileNameW(module, file.data(), DWORD(file.size()));
            std::printf(" %ls+%#llx", module ? std::filesystem::path{file.data()}.filename().c_str() : L"?", places[i] - reinterpret_cast<u64>(module));
        }
        std::printf("\n");
        LocalFree(name), CloseHandle(thread);
    }
    CloseHandle(all);
}

/// Before each submission of the careful run, once the recorder has made all before it.
void TapeSubmission(const Guest& guest) {
    if (!g_tape.on) return;
    const u32 last = g_tape.submission++;
    guest.note_from(g_tape.submission);
    guest.recorded();
    auto& [number, progress] = g_tape.through.emplace_back();
    number = last;
    for (u32 of = 0; of < progress.size(); ++of) progress[of] = g_tape.before[of] + guest.progress(of);
}
/// The careful run's picture is through.
void TapePicture(const Guest& guest) {
    if (!g_tape.on) return;
    for (u32 of = 0; of < g_tape.before.size(); ++of) g_tape.before[of] += guest.progress(of);
}

/// Everything is as it was when the tape began. Returns how long each picture took, from when it was through to when the next was.
std::vector<double> Fly(const Guest& guest, const Options& options, const auto& set_signals) {
    using Clock = std::chrono::steady_clock;
    u64 labels_kept = 0;
    for (auto& step : g_tape.steps) { // a label nobody on the card waits for is left out: then the recorder is all there is to wait for
        if (step.label == 0) continue;
        const u32* const words = g_tape.words.data() + step.at;
        const bool kept = guest.waited(words[0] | u64{words[1]} << 32, step.count * 4) != 0;
        u32& number = kept ? step.number : step.made;
        number = std::max(number, step.label), labels_kept += kept;
    }
    std::printf("%llu writes lie over a label a queue waits for\n", labels_kept);
    guest.reset_progress();
    const u32 base = guest.through(); // (0 at the first flight)
    if (base != 0) Fail("one flight a run");
    for (const auto& [number, progress] : g_tape.through) {
        if (number != 0) guest.expect(number, progress.data());
    }
    guest.expect(g_tape.submission, g_tape.before.data());
    u64 waits = 0, waits_made = 0, pushed = 0;
    double waited_made = 0, waited = 0, waited_pace = 0;
    std::vector<Clock::time_point> done;
    std::vector<u32> ends; ///< by picture: its last submission
    std::vector<double> times;
    const auto look = [&] { // which pictures are through by now
        while (done.size() < ends.size() && guest.through() >= ends[done.size()]) done.push_back(Clock::now());
    };
    u32 last = 0; ///< the submission handed in last
    const auto wait_for = [&](u32 submission, double& sum, u32 (*reached)()) {
        if (reached() >= submission) return;
        const auto from = Clock::now();
        const auto limit = from + std::chrono::milliseconds{options.limit_ms};
        auto push = from + std::chrono::microseconds{500};
        ++(reached == guest.made ? waits_made : waits);
        while (reached() < submission) {
            look();
            const auto now = Clock::now();
            if (now > push) guest.hand_in(), ++pushed, push = now + std::chrono::milliseconds{2};
            if (now > limit) {
                std::printf("HANGS: submission %u of %u does not come through; the recorder is at %u, the card at %u, handed in %u\n", submission, g_tape.submission, guest.made(), guest.through(), last);
                const auto wanted = std::ranges::find(g_tape.through, submission, [](const auto& entry) { return entry.first; });
                for (u32 of = 0; wanted != g_tape.through.end() && of < 64; ++of) {
                    if (guest.progress(of) < wanted->second[of]) std::printf("  queue %u is at %llu, it has to be at %llu\n", of, guest.progress(of), wanted->second[of]);
                }
                std::fflush(stdout), guest.drain(1000); // (says what stands)
                TellThreads();
                End(Hangs);
            }
            YieldProcessor();
        }
        sum += std::chrono::duration<double, std::milli>(Clock::now() - from).count();
    };
    u32 picture = 0;
    const auto began = Clock::now();
    std::map<std::string, double> work_before;
    std::map<std::array<u64, 3>, std::pair<double, u32>> who; ///< by place (1 MB), size of the use, submissions since: what was waited for
    for (const auto& step : g_tape.steps) {
        const u32* const words = g_tape.words.data() + step.at;
        switch (step.what) {
        case Tape::Do::Write: {
            const u64 address = words[0] | u64{words[1]} << 32;
            wait_for(step.made, waited_made, guest.made);
            if (step.number != 0 && guest.through() < step.number) {
                const double before = waited;
                const u32 behind = last - step.number;
                wait_for(step.number, waited, guest.through);
                auto& [ms, times_here] = who[{address >> 20, step.size, std::min(behind, 99u)}];
                ms += waited - before, ++times_here;
            }
            for (u64 i = 0; i < step.count; ++i) Word(address + i * 4) = words[2 + i];
            break;
        }
        case Tape::Do::Signals: {
            RytyReplay::SignalState now;
            std::memcpy(&now, words, sizeof(now));
            set_signals(now);
            break;
        }
        case Tape::Do::Submit: {
            const u32 count = u32(step.count);
            std::vector<const u32*> draws(count), constants(count);
            std::vector<u32> draw_bytes(count), constant_bytes(count);
            for (u32 i = 0; i < count; ++i) {
                RytyReplay::Pair pair;
                std::memcpy(&pair, words + i * sizeof(pair) / 4, sizeof(pair));
                draws[i] = reinterpret_cast<const u32*>(pair.draws), constants[i] = reinterpret_cast<const u32*>(pair.constants);
                draw_bytes[i] = pair.draw_bytes, constant_bytes[i] = pair.constant_bytes;
            }
            if (guest.submit(count, draws.data(), draw_bytes.data(), constants.data(), constant_bytes.data()) != 0) Fail("a submission");
            last = step.number;
            break;
        }
        case Tape::Do::DingDong: guest.ding_dong(step.queue, u32(step.count)), last = step.number; break;
        case Tape::Do::SubmitDone: guest.submit_done(); break;
        case Tape::Do::Flip: guest.flip(guest.handle, s32(step.queue), 5, step.number); break;
        case Tape::Do::Picture: // its end
            ends.push_back(last);
            if (ends.size() > options.flight) wait_for(ends[ends.size() - 1 - options.flight], waited_pace, guest.through);
            look();
            if (++picture == 20) work_before = ThreadWork();
            break;
        }
    }
    const auto handed = Clock::now();
    wait_for(g_tape.submission, waited_pace, guest.through), look();
    const double all = std::chrono::duration<double, std::milli>(Clock::now() - began).count();
    for (size_t i = 1; i < done.size(); ++i) times.push_back(std::chrono::duration<double, std::milli>(done[i] - done[i - 1]).count());
    std::printf("flight: %u pictures in %.0f ms, %.2f ms a picture; %llu waits, %.2f ms a picture for memory in use, %.2f ms for the picture %u before; handed in %llu times; the last left %.1f ms before the end\n",
                picture, all, all / picture, waits, waited / picture, waited_pace / picture, options.flight, pushed, std::chrono::duration<double, std::milli>(began + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double, std::milli>(all)) - handed).count());
    std::vector<std::pair<double, std::array<u64, 3>>> longest;
    for (const auto& [place, sum] : who) longest.emplace_back(sum.first, place);
    std::ranges::sort(longest, std::greater{});
    for (size_t i = 0; i < std::min<size_t>(longest.size(), 24); ++i) {
        const auto& [ms, place] = longest[i];
        std::printf("  waited %.2f ms a picture, %u times, to write at %#llx, used by 1 << %llu bytes, %llu submissions before\n", ms / picture, who[place].second, place[0] << 20, place[1], place[2]);
    }
    std::printf("the recorder was waited for %llu times, %.2f ms a picture\n", waits_made, waited_made / picture);
    if (picture > 40) {
        std::vector<std::pair<double, std::string>> threads;
        for (const auto& [name, ms] : ThreadWork()) threads.emplace_back((ms - work_before[name]) / (picture - 20), name);
        std::ranges::sort(threads, std::greater{});
        std::printf("work a picture:");
        for (size_t i = 0; i < std::min<size_t>(threads.size(), 8); ++i) std::printf(" %s %.2f ms,", threads[i].second.c_str(), threads[i].first);
        std::printf("\n");
    }
    return times;
}
