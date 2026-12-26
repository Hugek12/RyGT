// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// DIAG-SGT-522: of tools/replay.cpp: saving a running game's memory from outside, and playing a recorded picture.

// ---- the memory of the game, saved ----

/// memory.idx: a line for each. 'm': committed pages of one kind; 'd': bytes that are not all zero, and where memory.bin has them.
constexpr u64 kArena = 0x200000000, kArenaEnd = 0xfc00000000;
constexpr u64 kBlock = 64 << 10;

/// Stops a process as long as it lives. If this program ends, however that is, Windows lets the other one go on.
class Stop {
public:
    explicit Stop(HANDLE process_) : process{process_} {
        const HMODULE nt = GetModuleHandleW(L"ntdll.dll");
        const auto create = reinterpret_cast<LONG(NTAPI*)(HANDLE*, ACCESS_MASK, void*, HANDLE, u64)>(GetProcAddress(nt, "NtCreateProcessStateChange"));
        change = reinterpret_cast<LONG(NTAPI*)(HANDLE, HANDLE, u32, void*, SIZE_T, u64)>(GetProcAddress(nt, "NtChangeProcessState"));
        if (!create || !change || create(&handle, MAXIMUM_ALLOWED, nullptr, process, 0) < 0) {
            handle = nullptr;
            return;
        }
        stopped = change(handle, process, 0, nullptr, 0, 0) >= 0;
    }
    ~Stop() {
        End();
    }
    void End() {
        if (stopped) change(handle, process, 1, nullptr, 0, 0);
        if (handle) CloseHandle(handle);
        stopped = false, handle = nullptr;
    }
    bool Holds() const {
        return stopped;
    }

private:
    HANDLE process{}, handle{};
    LONG(NTAPI* change)(HANDLE, HANDLE, u32, void*, SIZE_T, u64) = nullptr;
    bool stopped{};
};

bool AllZero(const std::uint8_t* at, u64 size) {
    return at[0] == 0 && std::memcmp(at, at + 1, size - 1) == 0;
}

/// The window the runtime leaves to the graphics driver (RYTY_INTEROP_BASE): nothing of the game's lies there, and some of it reads
/// at a tenth of the speed of memory.
constexpr u64 kDrivers = 0x8000000000, kDriversEnd = 0x9000000000;
constexpr u32 kFiles = 4; ///< memory-0.bin and so on, each written by a thread of its own

/// Of a series: what changed in the memory between the picture before and this one, as memory.idx.
std::string ChangesName(u32 number) {
    std::array<char, 32> name;
    std::snprintf(name.data(), name.size(), "changes-%03u.idx", number);
    return name.data();
}

/// Saves the memory of one game: all of it, and for a series what differs from the save before, page by page.
class Saver {
public:
    Saver(const std::filesystem::path& folder_, DWORD game) : folder{folder_}, process{OpenProcess(PROCESS_ALL_ACCESS, FALSE, game)} {
        ready = process != nullptr;
        for (u32 i = 0; i < kFiles; ++i) {
            auto& writer = writers[i];
            // Past Windows' cache: beside the game there is no room for it.
            writer.file = CreateFileW((folder / ("memory-" + std::to_string(i) + ".bin")).c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_FLAG_NO_BUFFERING, nullptr);
            writer.piece = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, kPiece, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
            writer.index.reserve(4 << 20);
            ready &= writer.file != INVALID_HANDLE_VALUE && writer.piece != nullptr;
        }
    }
    ~Saver() {
        for (auto& writer : writers) {
            if (writer.file != INVALID_HANDLE_VALUE) CloseHandle(writer.file);
            if (writer.piece) VirtualFree(writer.piece, 0, MEM_RELEASE);
        }
        if (process) CloseHandle(process);
    }
    Saver(const Saver&) = delete;
    Saver& operator=(const Saver&) = delete;

    bool Save(RytyReplay::Share& share);

private:
    static constexpr u64 kPiece = 4 << 20;
    static constexpr u64 kPage = 4096;
    struct Writer {
        HANDLE file = INVALID_HANDLE_VALUE;
        std::uint8_t* piece{};
        std::string index;
        u64 written{}, lost{};
    };
    struct Piece {
        u64 begin, size;
    };
    struct Closed {
        u64 begin, size;
        DWORD old;
    };
    using Hashes = std::array<u64, 512>; ///< of 2 MB, 0: not saved yet

    std::filesystem::path folder;
    HANDLE process{};
    std::array<Writer, kFiles> writers;
    std::unordered_map<u64, std::unique_ptr<Hashes>> hashes;
    std::vector<Piece> committed_before;
    bool ready{};
};

bool Saver::Save(RytyReplay::Share& share) {
    const u32 number = share.number;
    ULARGE_INTEGER room{};
    if (!GetDiskFreeSpaceExW(folder.c_str(), &room, nullptr, nullptr) || room.QuadPart < u64{20} << 30) {
        std::printf("less than 20 GB free there: not saved\n");
        return false;
    }
    std::uint32_t asked = RytyReplay::Asked;
    if (!ready || !share.state.compare_exchange_strong(asked, RytyReplay::Copying)) {
        std::printf(ready ? "the game did not wait\n" : "the files or the process cannot be opened\n");
        return false;
    }
    std::vector<Piece> pieces, committed_now;
    std::vector<Closed> closed;
    pieces.reserve(1 << 17), closed.reserve(1 << 16), committed_now.reserve(1 << 12);
    std::string index;
    index.reserve(number == 0 ? 8 << 20 : 1 << 20);
    u64 committed = 0, slow = 0, written_before = 0;
    for (auto& writer : writers) written_before += writer.written, writer.index.clear();
    std::atomic<bool> good = true;
    const u64 from = GetTickCount64();
    {
        Stop stop{process};
        if (!stop.Holds()) {
            std::printf("the game cannot be stopped from outside on this Windows\n");
            good = false;
        }
        if (const char* const die = std::getenv("RYTY_REPLAY_DIE"); die && die[0] == '1') { // recordtest --die
            Say("the helper dies while the game stands");
            Sleep(1000);
            End(Failed);
        }
        std::array<char, 96> line;
        const auto range = [&](u64 begin, u64 end) {
            for (u64 at = begin; good && at < end;) {
                MEMORY_BASIC_INFORMATION info{};
                if (!VirtualQueryEx(process, reinterpret_cast<void*>(at), &info, sizeof(info))) break;
                const u64 first = std::max(at, u64(info.BaseAddress)), last = std::min(end, u64(info.BaseAddress) + info.RegionSize);
                at = last;
                if (info.State != MEM_COMMIT || (info.Protect & PAGE_GUARD) != 0) continue;
                if ((info.Protect & (PAGE_WRITECOMBINE | PAGE_NOCACHE)) != 0) { // a driver's
                    slow += last - first;
                    continue;
                }
                committed += last - first;
                if (number == 0) {
                    index.append(line.data(), size_t(std::snprintf(line.data(), line.size(), "m %llx %llx %lx %lx\n", first, last - first, info.Protect, info.Type)));
                }
                if (!committed_now.empty() && committed_now.back().begin + committed_now.back().size == first) {
                    committed_now.back().size += last - first;
                } else {
                    committed_now.push_back({first, last - first});
                }
                // Pages the renderer watches are closed. The game stands still: nobody sees them open.
                if ((info.Protect & 0xff) == PAGE_NOACCESS || (info.Protect & 0xff) == PAGE_EXECUTE) {
                    DWORD old = 0;
                    if (VirtualProtectEx(process, reinterpret_cast<void*>(first), last - first, PAGE_READONLY, &old)) closed.push_back({first, last - first, old});
                }
                for (u64 part = first; part < last; part += kPiece) pieces.push_back({part, std::min(kPiece, last - part)});
                for (u64 group = first >> 21; group <= (last - 1) >> 21; ++group) {
                    if (auto& of = hashes[group]; !of) of = std::make_unique<Hashes>();
                }
            }
        };
        range(kImage, kImage + kImageSize);
        range(kArena, kDrivers);
        range(kDriversEnd, kArenaEnd);
        std::atomic<size_t> next{0};
        const auto work = [&](u32 of) {
            auto& writer = writers[of];
            std::array<char, 96> text;
            for (size_t i = 0; good && (i = next.fetch_add(1)) < pieces.size();) {
                const auto [begin, size] = pieces[i];
                SIZE_T got = 0;
                if (!ReadProcessMemory(process, reinterpret_cast<void*>(begin), writer.piece, size, &got) || got != size) {
                    writer.lost += size;
                    continue;
                }
                std::array<bool, kPiece / kPage> wanted{};
                for (u64 page = 0; page < size; page += kPage) {
                    u64& known = (*hashes.find((begin + page) >> 21)->second)[(begin + page) >> 12 & 511]; // (each thread has pages of its own)
                    const u64 now = XXH3_64bits(writer.piece + page, kPage);
                    // The first time zeros are left out: that is what a replay's memory holds.
                    wanted[page / kPage] = known == 0 ? !AllZero(writer.piece + page, kPage) : known != now;
                    known = now;
                }
                const u64 step = number == 0 ? kBlock : kPage;
                const auto want = [&](u64 block) {
                    const auto first = wanted.begin() + block / kPage;
                    return std::any_of(first, first + (std::min(step, size - block) + kPage - 1) / kPage, [](bool one) { return one; });
                };
                for (u64 block = 0; block < size;) {
                    if (!want(block)) {
                        block += step;
                        continue;
                    }
                    u64 behind = block + step;
                    while (behind < size && want(behind)) behind += step;
                    const u64 bytes = std::min(behind, size) - block;
                    DWORD done = 0;
                    if (!WriteFile(writer.file, writer.piece + block, DWORD(bytes), &done, nullptr) || done != bytes) good = false;
                    writer.index.append(text.data(), size_t(std::snprintf(text.data(), text.size(), "d %llx %llx %llx %x\n", begin + block, bytes, writer.written, of)));
                    writer.written += bytes;
                    block = behind;
                }
                // The game must not stand longer than its own waits last.
                if (GetTickCount64() - from > 25000 && good.exchange(false)) std::printf("not through after 25 s: given up\n");
            }
        };
        {
            std::vector<std::jthread> threads;
            for (u32 i = 0; i < kFiles; ++i) threads.emplace_back(work, i);
        }
        for (auto& [begin, size, old] : closed) VirtualProtectEx(process, reinterpret_cast<void*>(begin), size, old, &old);
    }
    const u64 stood = GetTickCount64() - from;
    if (number != 0 && !std::ranges::equal(committed_now, committed_before, [](const Piece& a, const Piece& b) { return a.begin == b.begin && a.size == b.size; })) {
        std::array<char, 96> line;
        for (const auto& [begin, size] : committed_now) index.append(line.data(), size_t(std::snprintf(line.data(), line.size(), "m %llx %llx 0 0\n", begin, size)));
    }
    committed_before = std::move(committed_now);
    u64 written = 0, lost = 0;
    for (const auto& writer : writers) index += writer.index, written += writer.written, lost += writer.lost;
    std::ofstream{folder / (number == 0 ? std::string{"memory.idx"} : ChangesName(number)), std::ios::binary} << index;
    share.bytes = written - written_before;
    if (number == 0) {
        std::printf("%s: %llu MB committed, %llu MB written, %llu KB could not be read, %llu MB of a driver's left out; the game stood for %.1f s\n",
                    good ? "saved" : "NOT saved", committed >> 20, written >> 20, lost >> 10, slow >> 20, double(stood) / 1000);
    } else {
        std::printf("%s %u: %.1f MB changed, the game stood for %.2f s\n", good ? "picture" : "NOT saved: picture", number, double(share.bytes) / (1 << 20), double(stood) / 1000);
    }
    std::fflush(stdout);
    return good;
}

/// Waits for the renderer in the game to ask, until it is ended itself or, with --once, has saved one.
int Record(bool once, bool series) {
    const u32 last = series ? RytyReplay::kNoMore : 0; // --once: ends after that one
    std::unique_ptr<Saver> saver;
    const HANDLE file = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(RytyReplay::Share), RytyReplay::kShareName);
    if (!file || GetLastError() == ERROR_ALREADY_EXISTS) Fail("another ryty-replay is waiting already");
    auto* const share = static_cast<RytyReplay::Share*>(MapViewOfFile(file, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(RytyReplay::Share)));
    if (!share) Fail("no shared memory");
    share->version = RytyReplay::kShareVersion;
    share->helper = GetCurrentProcessId();
    Say("waiting for the game to ask");
    while (true) {
        if (share->state == RytyReplay::Asked) {
            bool saved = false;
            if (share->number == RytyReplay::kNoMore) {
                saver.reset();
                std::uint32_t asked = RytyReplay::Asked;
                saved = share->state.compare_exchange_strong(asked, RytyReplay::Copying);
            } else {
                if (share->number == 0) saver = std::make_unique<Saver>(share->folder, share->process);
                if (saver) saved = saver->Save(*share);
            }
            std::uint32_t copying = RytyReplay::Copying;
            share->state.compare_exchange_strong(copying, saved ? RytyReplay::Done : RytyReplay::Failed);
            if (once && share->number == last) {
                Sleep(500);
                return saved ? Equal : Failed;
            }
        }
        Sleep(1);
    }
}

// ---- a recorded picture, played ----

struct Mapped {
    u64 begin, end;
};

/// In one or in several that touch.
bool IsMapped(const std::vector<Mapped>& mapped, u64 at, u64 size) {
    auto it = std::ranges::upper_bound(mapped, at, {}, &Mapped::begin);
    if (it == mapped.begin()) return false;
    for (u64 end = std::prev(it)->end; at + size > end; ++it) {
        if (it == mapped.end() || it->begin != end) return false;
        end = it->end;
    }
    return true;
}

/// The recorded memory at its own addresses. Two addresses of the same direct memory become two memories here.
std::vector<Mapped> LoadMemory(const Guest& guest, const Options& options, const std::set<u64>& game_pages) {
    const auto& folder = options.recording;
    std::ifstream index{folder / "memory.idx"};
    std::vector<Mapped> wanted;
    struct Bytes {
        u64 to, size, from;
        u32 file;
    };
    std::vector<Bytes> bytes;
    constexpr u64 kPage = 16 << 10;
    std::vector<Mapped> ranges;
    const auto read = [&](std::ifstream& from, bool first) {
        std::string kind;
        while (from >> kind >> std::hex) {
            u64 a = 0, b = 0, c = 0;
            if (kind == "m") {
                u64 protect = 0, type = 0;
                from >> a >> b >> protect >> type;
                if (a >= kArena) ranges.push_back({a & ~(kPage - 1), (a + b + kPage - 1) & ~(kPage - 1)}); // (the game's program: below)
            } else {
                u32 number = 0;
                from >> a >> b >> c >> number;
                if (first) bytes.push_back({a, b, c, number});
            }
        }
    };
    read(index, true);
    for (u32 number = 1;; ++number) { // what a series maps later is there from the start
        std::ifstream changes{folder / ChangesName(number)};
        if (!changes) break;
        read(changes, false);
    }
    std::ranges::sort(ranges, {}, &Mapped::begin);
    for (const auto& [begin, end] : ranges) {
        if (!wanted.empty() && begin <= wanted.back().end) {
            wanted.back().end = std::max(wanted.back().end, end);
        } else {
            wanted.push_back({begin, end});
        }
    }
    if (wanted.empty()) Fail("no memory.idx in " + folder.string());
    std::vector<Mapped> mapped;
    u64 missing = 0, total = 0;
    // A range that cannot be had whole is tried in halves: two mappings of the game's that touch may lie in different windows of the
    // address space, and a page the runtime keeps to itself must not cost all of its neighbours.
    const auto map = [&](auto&& self, u64 begin, u64 end) -> void {
        const u64 size = end - begin;
        s64 place = -1;
        void* at = reinterpret_cast<void*>(begin);
        const int allocated = guest.allocate(0, s64{13824} << 20, size, 0, 3, &place);
        const int there = allocated == 0 ? guest.map(&at, size, 0x33, 0x10, place, 0) : allocated;
        if (there == 0 && u64(at) == begin) {
            mapped.push_back({begin, end});
            total += size;
            return;
        }
        if (size <= kPage) {
            missing += size;
            std::printf("not mapped: %#llx+%#llx (%#x)\n", begin, size, u32(there));
            return;
        }
        // At a round address, if there is one between.
        u64 middle = 0;
        for (u64 round = u64{1} << 36; middle <= begin || middle >= end; round >>= 1) middle = (end - 1) & ~(round - 1);
        self(self, begin, middle);
        self(self, middle, end);
    };
    for (const auto& [begin, end] : wanted) map(map, begin, end);
    std::ranges::sort(mapped, {}, &Mapped::begin);
    if (!VirtualAlloc(reinterpret_cast<void*>(kImage), kImageSize, MEM_COMMIT, PAGE_READWRITE)) Fail("no memory for the game's program");
    const auto there = [&](u64 at, u64 size) {
        if (at >= kImage && at + size <= kImage + kImageSize) return true;
        return IsMapped(mapped, at, size);
    };
    std::atomic<u64> left_out = 0;
    {
        std::vector<std::jthread> threads;
        for (u32 number = 0; number < kFiles; ++number) {
            threads.emplace_back([&, number] {
                const HANDLE file = CreateFileW((folder / ("memory-" + std::to_string(number) + ".bin")).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                                OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
                if (file == INVALID_HANDLE_VALUE) Fail("a file of the memory is missing");
                for (const auto& [to, size, from, of] : bytes) {
                    if (of != number) continue;
                    if (!there(to, size)) {
                        left_out += size;
                        continue;
                    }
                    const LARGE_INTEGER place{.QuadPart = LONGLONG(from)};
                    DWORD done = 0;
                    if (!SetFilePointerEx(file, place, nullptr, FILE_BEGIN) || !ReadFile(file, reinterpret_cast<void*>(to), DWORD(size), &done, nullptr) || done != size) {
                        Fail("the memory's files end early");
                    }
                }
                CloseHandle(file);
            });
        }
    }
    // What the card held newer than that, over it.
    if (std::ifstream card{folder / "card-memory.bin", std::ios::binary}; card && !options.no_card) {
        std::array<u64, 4> laid{};
        u64 no_place = 0, the_games = 0;
        std::vector<char> bytes;
        for (RytyReplay::CardMemory head; card.read(reinterpret_cast<char*>(&head), sizeof(head));) {
            if (head.kind > 3 || (options.card_kinds >> head.kind & 1) == 0) {
                card.seekg(std::streamoff(head.bytes), std::ios::cur);
                continue;
            }
            bytes.resize(head.bytes);
            card.read(bytes.data(), std::streamsize(head.bytes));
            for (u64 done = 0; done < head.bytes;) { // by pages
                const u64 at = head.address + done, size = std::min((at | 4095) + 1 - at, head.bytes - done);
                if (game_pages.contains(at >> 12)) {
                    the_games += size;
                } else if (!there(at, size)) {
                    no_place += size;
                } else {
                    std::memcpy(reinterpret_cast<void*>(at), bytes.data() + done, size);
                    laid[head.kind] += size;
                }
                done += size;
            }
        }
        std::printf("the card's, laid over it: %llu MB of buffers, %llu MB of buffers it may have written, %llu MB of pictures; %llu MB have no place, %llu KB are the game's\n",
                    laid[1] >> 20, laid[2] >> 20, laid[3] >> 20, no_place >> 20, the_games >> 10);
    }
    std::printf("memory: %llu MB in %zu pieces; %llu MB could not be mapped, %llu MB of bytes left out\n", total >> 20, mapped.size(), missing >> 20,
                left_out.load() >> 20);
    return mapped;
}

struct Recorded {
    std::vector<std::uint8_t> data;
    std::vector<std::pair<RytyReplay::Event, const std::uint8_t*>> events;

    template <typename Body>
    static Body As(const std::uint8_t* body) {
        Body to;
        std::memcpy(&to, body, sizeof(to));
        return to;
    }
};

std::filesystem::path PictureFile(const std::filesystem::path& folder, u32 number) {
    std::array<char, 32> name;
    std::snprintf(name.data(), name.size(), number == 0 ? "picture.bin" : "picture-%03u.bin", number);
    return folder / name.data();
}

Recorded ReadPicture(const std::filesystem::path& folder, u32 number = 0) {
    Recorded recorded;
    std::ifstream file{PictureFile(folder, number), std::ios::binary};
    recorded.data.assign(std::istreambuf_iterator<char>{file}, {});
    RytyReplay::Head head{};
    if (recorded.data.size() < sizeof(head)) Fail("no picture.bin in " + folder.string());
    std::memcpy(&head, recorded.data.data(), sizeof(head));
    if (std::memcmp(head.name, RytyReplay::kName, sizeof(head.name)) != 0 || head.version != RytyReplay::kVersion) Fail("picture.bin is of another version");
    if (!RytyReplay::ForEachEvent(recorded.data.data() + head.head_bytes, recorded.data.size() - head.head_bytes,
                                  [&](const RytyReplay::Event& event, const std::uint8_t* body) { recorded.events.emplace_back(event, body); })) {
        Fail("picture.bin ends early");
    }
    return recorded;
}

/// What each named thread of this process has worked so far, in milliseconds (a thread that waits in a loop counts as working).
std::map<std::string, double> ThreadWork() {
    std::map<std::string, double> work;
    const HANDLE all = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 entry{.dwSize = sizeof(entry)};
    for (BOOL more = Thread32First(all, &entry); more; more = Thread32Next(all, &entry)) {
        if (entry.th32OwnerProcessID != GetCurrentProcessId()) continue;
        const HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ThreadID);
        if (!thread) continue;
        PWSTR name = nullptr;
        FILETIME made, ended, kernel, user;
        if (SUCCEEDED(GetThreadDescription(thread, &name)) && name && *name && GetThreadTimes(thread, &made, &ended, &kernel, &user)) {
            const auto ms = [](const FILETIME& time) { return double(u64{time.dwHighDateTime} << 32 | time.dwLowDateTime) / 1e4; };
            work[std::filesystem::path{name}.string()] += ms(kernel) + ms(user);
        }
        if (name) LocalFree(name);
        CloseHandle(thread);
    }
    CloseHandle(all);
    return work;
}

struct Queue {
    RytyReplay::QueueState state;
    u32 number;
};
/// A compute queue's command buffer as it was decoded.
struct HeldWords {
    u64 address;
    u32 queue, words;
    const std::uint8_t* data;
};
struct LabelCame {
    u64 number, address;
    u32 bytes;
    const std::uint8_t* value;
    bool tells; ///< its value differs from the one before, so that it can be seen to have come
};

/// One recorded picture, read.
struct Scene {
    explicit Scene(Recorded&& from);

    Recorded recorded;
    std::vector<Queue> queues;
    std::map<s32, std::vector<RytyReplay::DisplaySlot>> groups;
    RytyReplay::SignalState signals{};
    std::vector<s32> flips;
    s32 shown = 0;
    u64 flip_labels = 0; ///< where they lay in the game
    std::map<std::pair<u32, u64>, std::vector<HeldWords>> held; ///< by queue and address, in the order they were decoded
    std::vector<LabelCame> labels;
    std::set<u64> written; ///< pages the game wrote before one of its submissions: each gets its bytes just before that one
};

Scene::Scene(Recorded&& from) : recorded{std::move(from)} {
    using RytyReplay::Kind;
    bool signals_known = false;
    for (const auto& [event, body] : recorded.events) {
        switch (Kind(event.kind)) {
        case Kind::Queue: queues.push_back({Recorded::As<RytyReplay::QueueState>(body), event.queue}); break;
        case Kind::Display: {
            const auto display = Recorded::As<RytyReplay::DisplayState>(body);
            shown = std::max(display.shown, 0), flip_labels = display.labels;
            break;
        }
        case Kind::Slot: {
            const auto slot = Recorded::As<RytyReplay::DisplaySlot>(body);
            groups[slot.group].push_back(slot);
            break;
        }
        case Kind::Signals:
            if (!signals_known) signals = Recorded::As<RytyReplay::SignalState>(body), signals_known = true;
            break;
        case Kind::Flip: flips.push_back(Recorded::As<RytyReplay::FlipCall>(body).index); break;
        // GT7 writes the memory of a compute queue's command buffers again within a picture. Each gets its words back just before it
        // is handed in, and only once the queue that read the ones before is through with them.
        case Kind::CommandBuffer: {
            const auto commands = Recorded::As<RytyReplay::Commands>(body);
            if ((commands.flags & RytyReplay::Held) != 0) {
                held[{event.queue, commands.address}].push_back({commands.address, event.queue, commands.words, body + sizeof(commands)});
            }
            break;
        }
        case Kind::Memory: {
            const auto write = Recorded::As<RytyReplay::MemoryWrite>(body);
            for (u64 page = write.address; page < write.address + write.bytes; page += 4096) written.insert(page);
            break;
        }
        // The same pages hold labels first: the game waits until the card has written those before it puts commands there. A label
        // that came later would lie in the middle of them.
        case Kind::Label: {
            const auto label = Recorded::As<RytyReplay::LabelWrite>(body);
            const auto* const value = body + sizeof(label);
            if (label.bytes != 0 && label.address >= kArena) {
                labels.push_back({event.number, label.address, label.bytes, value, label.before_bytes < label.bytes || std::memcmp(value, value + label.bytes, label.bytes) != 0});
            }
            break;
        }
        default: break;
        }
    }
    // A queue begins where its first work does. (Recorded while a loop of this program ran, it stood where the loop before ended.)
    for (auto& queue : queues) {
        for (const auto& [event, body] : recorded.events) {
            if (Kind(event.kind) != Kind::DingDong || event.queue != queue.number) continue;
            queue.state.next = queue.state.read_value = Recorded::As<RytyReplay::DingDongHead>(body).from;
            break;
        }
    }
}

/// A page that is right already is not touched: to the renderer each touch is a write of the game's.
bool LayPage(const Guest& guest, u64 page, const void* bytes, u64 size) {
    const bool image = page >= kImage && page + size <= kImage + kImageSize;
    if (!image && guest.hash(page, size) == XXH3_64bits(bytes, size)) return false;
    std::memcpy(reinterpret_cast<void*>(page), bytes, size);
    return true;
}

/// What the game's memory had other at the end of picture `number` than at the end of the one before. `end` false: before it is played,
/// all but the pages that are written in between; true: after it, those.
void LayChanges(const Guest& guest, const std::filesystem::path& folder, u32 number, const std::vector<Mapped>& mapped, const std::set<u64>& written, bool end) {
    static std::array<std::ifstream, kFiles> files;
    std::ifstream index{folder / ChangesName(number)};
    if (!index) Fail("no " + ChangesName(number));
    constexpr u64 kPage = 4096;
    u64 laid = 0, same = 0, no_place = 0;
    std::vector<char> bytes;
    std::string kind;
    while (index >> kind >> std::hex) {
        u64 to = 0, size = 0, from = 0, of = 0;
        index >> to >> size >> from >> of;
        if (kind != "d") continue;
        auto& file = files[of % kFiles];
        if (!file.is_open()) file.open(folder / ("memory-" + std::to_string(of) + ".bin"), std::ios::binary);
        bytes.resize(size);
        if (!file.seekg(std::streamoff(from)) || !file.read(bytes.data(), std::streamsize(size))) Fail("the memory's files end early");
        const bool image = to >= kImage && to + size <= kImage + kImageSize;
        if (!image && !IsMapped(mapped, to, size)) {
            no_place += size;
            continue;
        }
        for (u64 page = 0; page < size; page += kPage) {
            const u64 part = std::min(kPage, size - page);
            if (written.contains(to + page) != end) continue;
            (LayPage(guest, to + page, bytes.data() + page, part) ? laid : same) += part;
        }
    }
    if (!end) std::printf("picture %u: %.1f MB of the memory laid, %.1f MB were right already, %.1f MB have no place\n", number, double(laid) / (1 << 20),
                double(same) / (1 << 20), double(no_place) / (1 << 20));
}

/// --heap: whether anything has written over the heap since the last look.
void LookAtHeap(const Options& options, u32 loop, const char* after) {
    if (!options.heap) return;
    std::array<HANDLE, 64> heaps{};
    const DWORD count = std::min<DWORD>(GetProcessHeaps(DWORD(heaps.size()), heaps.data()), DWORD(heaps.size()));
    for (DWORD i = 0; i < count; ++i) {
        if (HeapValidate(heaps[i], 0, nullptr)) continue;
        std::printf("THE HEAP IS WRITTEN OVER: number %lu of %lu, loop %u, after %s\n", i, count, loop, after);
        End(Failed);
    }
}

int Play(const Options& options) {
    using RytyReplay::Kind;
    std::vector<std::unique_ptr<Scene>> scenes; // the first is played `loops` times, the others of a series once each
    scenes.push_back(std::make_unique<Scene>(ReadPicture(options.recording)));
    while (scenes.size() < options.pictures && std::filesystem::exists(PictureFile(options.recording, u32(scenes.size())))) {
        scenes.push_back(std::make_unique<Scene>(ReadPicture(options.recording, u32(scenes.size()))));
    }
    Scene* scene = scenes[0].get();
    const u32 loops = options.loops + u32(scenes.size()) - 1;
    const Guest guest = Start(options);
    // Pages with the game's commands, rings and labels: nothing of the card's is laid there.
    std::set<u64> game_pages;
    const auto keep_pages = [&](u64 begin, u64 bytes) { for (u64 page = begin >> 12; bytes && page <= (begin + bytes - 1) >> 12; ++page) game_pages.insert(page); };
    for (const auto& [event, body] : scene->recorded.events) {
        if (Kind(event.kind) == Kind::CommandBuffer) {
            const auto commands = Recorded::As<RytyReplay::Commands>(body);
            if ((commands.flags & RytyReplay::NotTheGames) == 0) keep_pages(commands.address, u64{commands.words} * 4);
        } else if (Kind(event.kind) == Kind::Label) {
            const auto label = Recorded::As<RytyReplay::LabelWrite>(body);
            keep_pages(label.address, std::max(label.bytes, 4u));
        } else if (Kind(event.kind) == Kind::Queue) {
            const auto queue = Recorded::As<RytyReplay::QueueState>(body);
            keep_pages(queue.ring, u64{queue.ring_words} * 4), keep_pages(queue.read_pointer, 4);
        }
    }
    const auto mapped = LoadMemory(guest, options, game_pages);

    // Memory as it was before the picture: labels from the last write to the first. (Some lie inside command buffers.)
    const auto labels_back = [&] {
        for (const auto& [event, body] : std::views::reverse(scene->recorded.events)) {
            if (Kind(event.kind) != Kind::Label) continue;
            const auto label = Recorded::As<RytyReplay::LabelWrite>(body);
            if (label.before_bytes) std::memcpy(reinterpret_cast<void*>(label.address), body + sizeof(label) + label.bytes, label.before_bytes);
        }
    };

    // What was decoded has to be there.
    const auto look_at_commands = [&] {
        u32 compared = 0, changed = 0, foreign = 0;
        std::vector<u64> rewinds;
        for (const auto& [event, body] : scene->recorded.events) {
            if (Kind(event.kind) == Kind::Rewind) rewinds.push_back(Recorded::As<RytyReplay::Commands>(body).address);
            if (Kind(event.kind) == Kind::Wait) foreign += Recorded::As<RytyReplay::WaitPacket>(body).memory == 2;
        }
        for (const auto& [event, body] : scene->recorded.events) {
            if (Kind(event.kind) != Kind::CommandBuffer) continue;
            const auto commands = Recorded::As<RytyReplay::Commands>(body);
            const u64 end = commands.address + u64{commands.words} * 4;
            if ((commands.flags & (RytyReplay::NotTheGames | RytyReplay::Held)) != 0 || commands.words == 0) continue;
            if (std::ranges::any_of(rewinds, [&](u64 at) { return at >= commands.address && at < end; })) continue;
            ++compared;
            if (guest.hash(commands.address, end - commands.address) != commands.hash && ++changed <= 5) {
                std::printf("changed after it was decoded: commands at %#llx, %u words\n", commands.address, commands.words);
            }
        }
        std::printf("%u of %u command buffers are not as they were decoded; %u waits for flips' labels\n", changed, compared, foreign);
        // A flip's label lies in the renderer's own memory, elsewhere in each run: the packet is told where it is in this one.
        const u64 labels_then = scene->flip_labels;
        u64 labels_now = 0;
        guest.labels(guest.handle, &labels_now);
        for (const auto& [event, body] : scene->recorded.events) {
            if (Kind(event.kind) != Kind::Wait) continue;
            const auto wait = Recorded::As<RytyReplay::WaitPacket>(body);
            if (wait.memory != 2) continue;
            if (wait.address < labels_then || wait.address >= labels_then + 16 * 8 || !guest.set_state) Fail("a queue waits for a word that is neither the game's nor a flip's");
            const u64 address = labels_now + (wait.address - labels_then);
            Word(wait.packet + 8) = u32(address) | (Word(wait.packet + 8) & 3), Word(wait.packet + 12) = u32(address >> 32);
        }
    };
    labels_back();
    look_at_commands();

    // The state the picture begins with.
    for (const auto& [group, slots] : scene->groups) {
        for (size_t first = 0; first < slots.size();) {
            size_t count = 1;
            while (first + count < slots.size() && slots[first + count].slot == slots[first].slot + s32(count)) ++count;
            std::vector<void*> addresses;
            for (size_t i = 0; i < count; ++i) addresses.push_back(reinterpret_cast<void*>(slots[first + i].address));
            BufferAttribute attribute;
            std::memcpy(&attribute, slots[first].attribute, sizeof(attribute));
            if (guest.register_buffers(guest.handle, slots[first].slot, addresses.data(), s32(count), &attribute) < 0) Fail("the display's buffers");
            first += count;
        }
    }
    // The queues have to get their own numbers, so the free ones between them are taken and given back.
    std::vector<int> fillers;
    for (const auto& [state, number] : scene->queues) {
        const u32 value = Word(state.read_pointer);
        int got = 0;
        while ((got = guest.map_queue(state.pipe, 0, state.ring, state.ring_words, reinterpret_cast<u32*>(state.read_pointer))) != int(number)) {
            if (got <= 0 || got > int(number)) Fail("compute queue " + std::to_string(number) + " cannot get its number");
            fillers.push_back(got);
        }
        Word(state.read_pointer) = value;
    }
    for (const int filler : fillers) guest.unmap_queue(u32(filler));
    const auto set = [&](const RytyReplay::SignalState& now) {
        const auto has = [&](u32 bit) { return int((now.bits & bit) != 0); };
        guest.set_state(has(RytyReplay::InRace), has(RytyReplay::RaceRunning), has(RytyReplay::OnTrack), has(RytyReplay::Ahead));
    };
    set(scene->signals);
    for (const auto& [event, body] : scene->recorded.events) {
        if (Kind(event.kind) == Kind::Registers && guest.set_registers(body, event.bytes) != 0) Fail("the recording is of another build of the renderer");
    }
    std::printf("%zu compute queues, %zu display groups, signals %#x, %u pictures a second at most\n", scene->queues.size(), scene->groups.size(), scene->signals.bits, scene->signals.refreshes);

    u64 not_seen = 0;
    std::set<u64> came; ///< in this loop: what is written over them later is not a sign that they are missing
    const auto labels_came = [&](u64 before, u64 begin, u64 end) {
        std::map<u64, const LabelCame*> last; ///< of several at one place the last one stays
        for (const LabelCame& label : scene->labels) {
            if (label.number < before && label.address < end && begin < label.address + label.bytes) last[label.address] = &label;
        }
        for (const auto& [address, label] : last) {
            if (!came.insert(label->number).second) continue;
            if (!label->tells) {
                ++not_seen;
                continue;
            }
            const auto limit = std::chrono::steady_clock::now() + std::chrono::milliseconds{options.limit_ms};
            while (std::memcmp(reinterpret_cast<const void*>(address), label->value, label->bytes) != 0) {
                if (std::chrono::steady_clock::now() > limit) {
                    std::printf("a label at %#llx does not come before its memory is written over\n", address);
                    End(Hangs);
                }
                YieldProcessor();
            }
        }
    };
    std::map<std::pair<u32, u64>, size_t> used;
    std::vector<HeldWords> read; ///< in this loop
    u64 waited_for = 0;
    // In the order they are decoded: a buffer, then what it calls, which has its own.
    const auto give_words = [&](auto&& self, u64 number_now, u32 queue, const u32* words, u32 count) -> void {
        for (u32 at = 0; at < count;) {
            const u32 header = words[at], kind = header >> 30;
            const u32 size = kind == 3 ? ((header >> 16 & 0x3fff) + 2) : kind == 0 ? ((header >> 16 & 0x3fff) + 2) : 1;
            if (kind == 3 && (header >> 8 & 0xff) == 0x3f && at + 3 < count) {
                const u64 address = words[at + 1] | u64{words[at + 2] & 0xffff} << 32;
                const auto it = scene->held.find({queue, address});
                size_t& number = used[{queue, address}];
                if (it != scene->held.end() && number < it->second.size()) {
                    const HeldWords& now = it->second[number++];
                    auto* const to = reinterpret_cast<void*>(address);
                    if (std::memcmp(to, now.data, u64{now.words} * 4) != 0) {
                        for (const HeldWords& before : read) {
                            if (before.address >= address + u64{now.words} * 4 || address >= before.address + u64{before.words} * 4) continue;
                            const auto limit = std::chrono::steady_clock::now() + std::chrono::milliseconds{options.limit_ms};
                            while (!guest.queue_idle(before.queue)) {
                                if (std::chrono::steady_clock::now() > limit) Fail("queue " + std::to_string(before.queue) + " does not finish with commands that are written over");
                                YieldProcessor();
                                ++waited_for;
                            }
                        }
                        labels_came(number_now, address & ~u64{4095}, (address + u64{now.words} * 4 + 4095) & ~u64{4095});
                        std::memcpy(to, now.data, u64{now.words} * 4);
                    }
                    read.push_back(now);
                    self(self, number_now, queue, reinterpret_cast<const u32*>(now.data), now.words);
                }
            }
            at += size;
        }
    };

    // What the game wrote for a submission, just before it. Work of the same queue may still have to read what lies there.
    std::vector<const std::uint8_t*> writes;
    std::set<u32> busy; ///< queues that got work in this loop
    u64 pages_written = 0, pages_waited = 0;
    const auto write_memory = [&](u64 number_now, u32 queue) {
        bool waited = !busy.contains(queue);
        for (const auto* const body : writes) {
            const auto write = Recorded::As<RytyReplay::MemoryWrite>(body);
            for (u64 page = 0; page < write.bytes; page += 4096) {
                const u64 at = write.address + page;
                const auto* const bytes = body + sizeof(write) + page;
                if (guest.hash(at, 4096) == XXH3_64bits(bytes, 4096)) continue;
                if (!waited) {
                    const auto limit = std::chrono::steady_clock::now() + std::chrono::milliseconds{options.limit_ms};
                    while (!guest.queue_idle(queue)) {
                        if (std::chrono::steady_clock::now() > limit) Fail("queue " + std::to_string(queue) + " does not finish with memory that is written over");
                        YieldProcessor();
                    }
                    guest.recorded();
                    waited = true, ++pages_waited;
                }
                labels_came(number_now, at, at + 4096);
                std::memcpy(reinterpret_cast<void*>(at), bytes, 4096);
                ++pages_written;
            }
        }
        writes.clear();
        busy.insert(queue);
    };

    std::ofstream result{options.result};
    if (!result) Fail("cannot write " + options.result.string());
    Say("playing");
    struct {
        u64 address = 0, size = 0;
        u32 kind = 0, first = 0, last = 0;
    } disturb;
    if (!options.disturb.empty()) std::swscanf(options.disturb.c_str(), L"%llx,%llx,%u,%u,%u", &disturb.address, &disturb.size, &disturb.kind, &disturb.first, &disturb.last);
    std::vector<double> times;
    for (u32 loop = 0; loop < loops; ++loop) {
        if (loop >= options.loops) {
            const u32 number = loop - options.loops + 1;
            if (number > 1) LayChanges(guest, options.recording, number - 1, mapped, scene->written, true);
            scene = scenes[number].get();
            LayChanges(guest, options.recording, number, mapped, scene->written, false);
            LookAtHeap(options, loop, "the changes were laid");
            labels_back();
            look_at_commands();
            set(scene->signals);
        } else {
            labels_back();
        }
        for (const auto& [state, number] : scene->queues) {
            Word(state.read_pointer) = state.read_value;
            guest.set_queue(number, state.next);
        }
        LookAtHeap(options, loop, "the labels were put back");
        used.clear(), read.clear(), came.clear(), writes.clear(), busy.clear();
        if (options.ask && loop + 1 + std::max(options.series, 1u) == options.loops && guest.ask(std::max(options.series, 1u)) == 0) Fail("nothing will be recorded");
        const auto from = std::chrono::steady_clock::now();
        std::thread disturbing;
        if (disturb.kind >= 3 && loop == disturb.first) {
            guest.disturb(disturb.address, disturb.size, disturb.kind);
        } else if (disturb.last != 0 && disturb.kind < 3 && loop >= disturb.first && loop <= disturb.last && guest.disturb) {
            disturbing = std::thread{[&, wait = std::chrono::microseconds{(loop * 7919u) % 70000}] {
                std::this_thread::sleep_for(wait);
                guest.disturb(disturb.address, disturb.size, disturb.kind);
            }};
        }
        for (const auto& [event, body] : scene->recorded.events) {
            switch (Kind(event.kind)) {
            case Kind::Signals: set(Recorded::As<RytyReplay::SignalState>(body)); break;
            case Kind::Memory: writes.push_back(body); break;
            case Kind::Submit: {
                write_memory(event.number, 0);
                const auto head = Recorded::As<RytyReplay::SubmitHead>(body);
                std::vector<const u32*> draws(head.count), constants(head.count);
                std::vector<u32> draw_bytes(head.count), constant_bytes(head.count);
                for (u32 i = 0; i < head.count; ++i) {
                    const auto pair = Recorded::As<RytyReplay::Pair>(body + sizeof(head) + i * sizeof(RytyReplay::Pair));
                    draws[i] = reinterpret_cast<const u32*>(pair.draws), constants[i] = reinterpret_cast<const u32*>(pair.constants);
                    draw_bytes[i] = pair.draw_bytes, constant_bytes[i] = pair.constant_bytes;
                }
                if (guest.submit(head.count, draws.data(), draw_bytes.data(), constants.data(), constant_bytes.data()) != 0) Fail("a submission");
                break;
            }
            case Kind::DingDong: {
                const auto head = Recorded::As<RytyReplay::DingDongHead>(body);
                const auto queue = std::ranges::find(scene->queues, event.queue, &Queue::number);
                if (queue == scene->queues.end()) Fail("a compute queue that is not known");
                const auto* const words = reinterpret_cast<const u32*>(body + sizeof(head));
                for (u32 i = 0; i < head.words; ++i) {
                    reinterpret_cast<u32*>(queue->state.ring)[(head.from + i) % queue->state.ring_words] = words[i];
                }
                write_memory(event.number, event.queue);
                give_words(give_words, event.number, event.queue, words, head.words);
                guest.ding_dong(event.queue, head.to);
                break;
            }
            case Kind::SubmitDone: guest.submit_done(); break;
            default: break;
            }
        }
        // One picture is shown a loop, or the renderer's picture number would stand still.
        guest.flip(guest.handle, scene->flips.empty() ? scene->shown : scene->flips.front(), 5, loop);
        for (size_t i = 1; loop >= options.loops && i < scene->flips.size(); ++i) guest.flip(guest.handle, scene->flips[i], 5, loop); // two recorded as one
        const int left = guest.drain(options.limit_ms);
        if (disturbing.joinable()) disturbing.join();
        if (left != 0) {
            std::printf("HANGS in loop %u (drain says %d)\n", loop, left);
            End(Hangs);
        }
        std::printf("loop %u done\n", loop), std::fflush(stdout);
        LookAtHeap(options, loop, "the picture was played");
        for (u32 i = 0; loop == options.gap_after && i < options.gap; ++i) {
            guest.submit_done();
            guest.flip(guest.handle, scene->flips.empty() ? scene->shown : scene->flips.front(), 5, loop);
            if (guest.drain(options.limit_ms) != 0) Fail("a picture with nothing in it");
        }
        times.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count());
        if (options.dump) {
            std::ofstream{options.result.parent_path() / ("dump-" + options.result.stem().string() + "-" + std::to_string(loop) + ".bin"), std::ios::binary}
                .write(reinterpret_cast<const char*>(options.dump), std::streamsize(kBlock));
        }
        // Between the first loops, which build pipelines, and those whose results are read.
        constexpr u32 Settled = 20;
        static std::map<std::string, double> before;
        if (loop == Settled) before = ThreadWork();
        if (loop + 1 == options.skip && loop > Settled) {
            std::vector<std::pair<double, std::string>> threads;
            for (const auto& [name, ms] : ThreadWork()) threads.emplace_back((ms - before[name]) / (loop - Settled), name);
            std::ranges::sort(threads, std::greater{});
            std::vector<double> settled(times.begin() + Settled + 1, times.end());
            std::ranges::sort(settled);
            std::printf("loops %u to %u: a picture takes %.2f ms (the middle one); work a picture:", Settled + 1, loop, settled[settled.size() / 2]);
            for (size_t i = 0; i < std::min<size_t>(threads.size(), 6); ++i) std::printf(" %s %.2f ms,", threads[i].second.c_str(), threads[i].first);
            std::printf("\n");
        }
        if (loop < options.skip) continue;
        for (const auto& [begin, end] : options.pictures > 1 && !options.memory_too ? std::vector<Mapped>{} : mapped) {
            for (u64 part = begin; part < end; part += kBlock) {
                const u64 size = std::min(kBlock, end - part);
                result << loop << ' ' << std::hex << part << ' ' << guest.hash(part, size) << std::dec << '\n';
            }
        }
        // Pictures of one place, shape and level are told apart by the order they were written in.
        struct Reading {
            std::ofstream& result;
            std::map<std::string, u32> met;
            std::filesystem::path look;
            u32 loop, left_out;
            bool light;  ///< of a series, what the game kept
            u32 number; ///< of the picture
        } reading{.result = result, .met = {}, .look = {}, .loop = loop, .left_out = 0, .light = scenes.size() > 1,
                  .number = loop < options.loops ? 0 : loop - options.loops + 1};
        if (loop + 1 == loops || reading.number != 0) reading.look = options.look;
        if (!reading.look.empty()) std::filesystem::create_directories(reading.look);
        const int unread = guest.pictures([](void* context, const RytyReplay::Picture* picture, const std::uint8_t* bytes) {
            auto& reading = *static_cast<Reading*>(context);
            const auto& p = *picture;
            const std::string name = RytyReplay::PictureName(p), key = name + "-" + std::to_string(reading.met[name]++);
            reading.left_out += bytes == nullptr;
            reading.result << reading.loop << ' ' << key << ' ' << std::hex << (bytes ? p.hash : 0) << std::dec << '\n';
            if (bytes && !reading.look.empty() && reading.light) {
                char number[8];
                std::snprintf(number, sizeof(number), "%03u-", reading.number);
                const auto keep = [&](const char* end, const char* data, u64 size) { std::ofstream{reading.look / (number + key + end), std::ios::binary}.write(data, std::streamsize(size)); };
                if (RytyReplay::IsLight(p)) keep(".raw", reinterpret_cast<const char*>(bytes), p.bytes);
                if (RytyReplay::IsDisplay(p)) {
                    const std::string small = RytyReplay::Shrunk(p, bytes);
                    keep("-small.raw", small.data(), small.size());
                }
            } else if (bytes && !reading.look.empty() && p.mip == 0 && p.width >= 256) {
                std::ofstream{reading.look / (key + ".raw"), std::ios::binary}.write(reinterpret_cast<const char*>(bytes), std::streamsize(p.bytes));
            }
        }, &reading, options.small);
        LookAtHeap(options, loop, "the card's pictures were read");
        if (unread != 0) Fail("the card's pictures cannot be read");
        if (loop + 1 == loops && not_seen) std::printf("%llu labels could not be waited for: they repeat their value\n", not_seen);
        if (loop + 1 == loops) {
            if (pages_written) std::printf("%llu pages written before their submissions, %llu times a queue was waited for\n", pages_written, pages_waited);
            std::printf("%zu kinds of pictures, %u levels not read; %llu passes were shared in all\n", reading.met.size(), reading.left_out, guest.sections());
        }
    }
    result.close();
    std::ranges::sort(times);
    std::printf("%u loops, a picture takes %.2f ms (the middle one; the first and slowest %.1f)\n", loops, times[times.size() / 2], times.back());
    End(Equal);
}