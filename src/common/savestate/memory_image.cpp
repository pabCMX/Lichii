// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <exception>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <numeric>
#include <random>
#include <span>
#include <stop_token>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

#include <fmt/format.h>
#include <zstd.h>

#include "common/cityhash.h"
#include "common/container/unordered_map.h"
#include "common/host_memory.h"
#include "common/logging.h"
#include "common/memory_detect.h"
#include "common/savestate/memory_image.h"
#include "common/savestate/parallel.h"
#include "common/savestate/progress.h"
#include "common/savestate/serializer.h"
#include "common/savestate/store_prefill.h"
#include "common/scope_exit.h"
#include "common/thread.h"

namespace Common::SaveState {

namespace {

constexpr u64 PageSize = 4096;
constexpr u64 BlockPages = 64;
constexpr u64 BlockSize = PageSize * BlockPages;
/// The buffer of packed frames of one host thread of a write.
constexpr u64 ChunkSize = 4 * 1024 * 1024;
/// Each write of a buffer starts and ends at a multiple of this, and the buffer's memory is
/// aligned to it, as a write that bypasses the file cache needs.
constexpr u64 FileAlign = 4096;
/// A failed write of a buffer is tried again this often, this long after the try before.
constexpr u32 WriteRetries = 3;
constexpr std::chrono::milliseconds WriteRetryDelay{50};
/// The store's folder. No state name and no slot folder has a '#'.
constexpr const char* StoreFolder = "#store";
/// The names of the slot tables that the store finds under its root.
constexpr const char* TableName = "memory.bin";

constexpr u32 TableMagic = Tag("LXMT");
constexpr u32 TableVersion = 1;
constexpr u32 FramesMagic = Tag("LXMF");
constexpr u32 FramesVersion = 2;
constexpr u64 MaxFrameTableBytes = u64{128} << 20;
constexpr u32 FrameMagic = Tag("LXFR");
constexpr u32 NoFrame = ~u32{0};

enum class FrameKind : u8 { Raw = 0, Zstd = 1 };
enum PageKind : u8 { ZeroPage = 0, StoredPage = 1 };

using StoreId = std::array<u8, 16>;

struct PageHash {
    u64 lo{};
    u64 hi{};
    bool operator==(const PageHash&) const = default;
};

PageHash HashPage(const u8* page) {
    const u128 hash = CityHash128(reinterpret_cast<const char*>(page), PageSize);
    return {hash[0], hash[1]};
}

/// The checksum of the store's small files and the slot tables.
u64 Checksum(const u8* data, size_t size) {
    return CityHash64(reinterpret_cast<const char*>(data), size);
}

/// Where a page is in the store: the frame and the page's place in it.
struct PageRef {
    u32 frame{NoFrame};
    u8 index{};
};

/// A frame is the new pages of one block of one save, packed together. On the disk it is a
/// FrameHeader and the packed pages, at `offset` in the file of its pack.
struct Frame {
    u64 offset{};
    u32 pack{};
    u32 size{}; ///< With the header
    u16 pages{};
    FrameKind kind{};
    bool live{};
    bool damaged{};
    bool skip_reuse{};
};

struct FrameHeader {
    u32 magic;
    u32 frame;
    u16 pages;
    u8 kind;
    u8 reserved;
    u32 data_size;
};
static_assert(sizeof(FrameHeader) == 16);

/// True when every byte is zero. It stops at the first 64 bytes that are not: most pages with
/// data have some in their first bytes, so only a zero page is read whole.
bool IsZero(const u8* data, u64 size) {
    u64 at = 0;
    for (; at + 64 <= size; at += 64) {
        u64 words[8];
        std::memcpy(words, data + at, sizeof(words));
        u64 bits = 0;
        for (const u64 word : words) {
            bits |= word;
        }
        if (bits != 0) {
            return false;
        }
    }
    for (; at < size; ++at) {
        if (data[at] != 0) {
            return false;
        }
    }
    return true;
}

/// The order in which the threads take the blocks: a fixed stride through all of them. Guest
/// memory has long runs of zero blocks, which read memory and write nothing to the file. Spread
/// out, they come between blocks that pack and write, so the threads do not all wait for the
/// same thing at once. Stride and count have no common factor, so each block comes once.
class SpreadOrder {
public:
    explicit SpreadOrder(size_t count) : count{count} {
        stride = (std::max)(size_t{1}, count / 8 * 5);
        while (count > 1 && std::gcd(stride, count) != 1) {
            ++stride;
        }
    }

    [[nodiscard]] size_t operator[](size_t index) const {
        return static_cast<size_t>((static_cast<u64>(index) * stride) % count);
    }

private:
    size_t count;
    size_t stride;
};

using Clock = std::chrono::steady_clock;

double MsSince(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

/// A sum of time that several host threads add to.
struct WorkTime {
    void Add(Clock::time_point from, Clock::time_point to) {
        ns.fetch_add(static_cast<u64>((to - from).count()), std::memory_order_relaxed);
    }
    [[nodiscard]] double Ms() const {
        return static_cast<double>(ns.load()) / 1e6;
    }
    std::atomic<u64> ns{};
};

/// The work times of one host thread of a pass. A thread adds to its own sums, so that the
/// threads do not share a cache line for each page.
struct PassTimes {
    Clock::duration hash{}, zero{}, zstd{}, file{}, copy{};
};

std::mutex write_failures_mutex;
std::function<u32()> write_failures;

/// The error code that SetPackWriteFailuresForTests gives this try of a pack write, 0 for none.
u32 InjectedWriteFailure() {
    std::scoped_lock lock{write_failures_mutex};
    return write_failures ? write_failures() : 0;
}

/// Takes the zero pages that a pass reads out of the working set while free RAM is low. A pass
/// reads every page of guest memory, and on Windows the read brings each page into the working set
/// of the process: several GiB, most of it zero pages. Without free RAM each page that comes in
/// waits until Windows has taken another one away. Pages with data stay: one that was changed
/// would go to the modified list, which is not free RAM. Only Windows does this.
class ZeroPageRelease {
public:
    /// Before the block of step `step`: every 16th step looks at the free RAM.
    void Step([[maybe_unused]] size_t step) {
#ifdef _WIN32
        // A GPU driver that gets no memory can hang the game, so this starts above 1 GiB.
        constexpr u64 LowBelow = u64{1280} << 20;
        if (step % 16 == 0) {
            low.store(GetAvailablePhysicalMemory().value_or(LowBelow) < LowBelow,
                      std::memory_order_relaxed);
        }
#endif
    }

    /// After the read of the block at `block`. Bit k of `zero_pages`: its page k is zero.
    void Release(const u8* block, u64 zero_pages) const {
        if (low.load(std::memory_order_relaxed)) {
            LeaveWorkingSet(block, zero_pages);
        }
    }

private:
    std::atomic<bool> low{};
};

double Ms(Clock::duration time) {
    return std::chrono::duration<double, std::milli>(time).count();
}

struct CompressFree {
    void operator()(ZSTD_CCtx* context) const {
        ZSTD_freeCCtx(context);
    }
};
struct DecompressFree {
    void operator()(ZSTD_DCtx* context) const {
        ZSTD_freeDCtx(context);
    }
};

bool DecodeFrame(u32 id, const Frame& frame, const u8* stored, u8* decoded, ZSTD_DCtx* context) {
    FrameHeader header{};
    std::memcpy(&header, stored, sizeof(header));
    if (header.magic != FrameMagic || header.frame != id || header.pages != frame.pages ||
        header.reserved != 0 || header.kind != static_cast<u8>(frame.kind) ||
        header.data_size != frame.size - sizeof(header)) {
        return false;
    }
    const u64 raw_size = u64{frame.pages} * PageSize;
    const u8* data = stored + sizeof(header);
    if (frame.kind == FrameKind::Raw) {
        if (header.data_size != raw_size) {
            return false;
        }
        std::memcpy(decoded, data, raw_size);
        return true;
    }
    return ZSTD_decompressDCtx(context, decoded, raw_size, data, header.data_size) == raw_size;
}

/// Bytes put after each other, for the small files of the store and the slot tables.
struct ByteWriter {
    std::vector<u8> bytes;
    template <typename T>
    void Put(const T& value) {
        const auto* data = reinterpret_cast<const u8*>(&value);
        bytes.insert(bytes.end(), data, data + sizeof(T));
    }
    void PutBytes(const void* data, size_t size) {
        const auto* first = static_cast<const u8*>(data);
        bytes.insert(bytes.end(), first, first + size);
    }
};

/// Reads what a ByteWriter wrote. A read past the end sets `ok` to false and reads zeros.
struct ByteReader {
    std::span<const u8> bytes;
    size_t at{};
    bool ok{true};
    template <typename T>
    T Get() {
        T value{};
        GetBytes(&value, sizeof(T));
        return value;
    }
    void GetBytes(void* out, size_t size) {
        if (!ok || size > bytes.size() - at) {
            ok = false;
            std::memset(out, 0, size);
            return;
        }
        std::memcpy(out, bytes.data() + at, size);
        at += size;
    }
    [[nodiscard]] size_t Left() const {
        return bytes.size() - at;
    }
};

std::optional<std::vector<u8>> ReadWhole(const std::filesystem::path& path,
                                         u64 limit = u64{1} << 32) {
    std::ifstream file{path, std::ios::binary};
    if (!file) {
        return std::nullopt;
    }
    file.seekg(0, std::ios::end);
    const std::streamoff size = file.tellg();
    if (size < 0 || static_cast<u64>(size) > limit) {
        return std::nullopt;
    }
    std::vector<u8> bytes(static_cast<size_t>(size));
    file.seekg(0);
    file.read(reinterpret_cast<char*>(bytes.data()), size);
    if (!file) {
        return std::nullopt;
    }
    return bytes;
}

/// Makes what was written to the file safe on the disk.
bool SyncFile(const std::filesystem::path& path) {
#ifdef _WIN32
    const HANDLE handle =
        CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return false;
    }
    const bool flushed = FlushFileBuffers(handle) != 0;
    CloseHandle(handle);
    return flushed;
#else
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    const bool synced = fsync(fd) == 0;
    close(fd);
    return synced;
#endif
}

/// Makes the changes of names in a folder (renames, new and deleted files) safe on the disk.
bool SyncFolderNames(const std::filesystem::path& folder) {
#ifdef _WIN32
    const HANDLE handle =
        CreateFileW(folder.c_str(), GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                    OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return false;
    }
    bool flushed = FlushFileBuffers(handle) != 0;
    if (!flushed) {
        // A folder that cannot be flushed: NTFS writes its changes of names to one log in
        // order, and the cleanup makes its frame table safe with a write-through rename after
        // this, which flushes that log with every change of names before it.
        wchar_t file_system[MAX_PATH + 1]{};
        flushed = GetVolumeInformationByHandleW(handle, nullptr, 0, nullptr, nullptr, nullptr,
                                                file_system, MAX_PATH + 1) &&
                  std::wstring_view{file_system} == L"NTFS";
    }
    CloseHandle(handle);
    return flushed;
#else
    const int fd = open(folder.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    const bool synced = fsync(fd) == 0;
    close(fd);
    return synced;
#endif
}

/// Renamed means the new file is visible but a power loss could bring the old one back.
enum class Written { No, Renamed, Durable };

/// Once the frame table is in place, its writer must keep the new packs even on a sync error.
Written RenameDurably(const std::filesystem::path& from, const std::filesystem::path& to) {
#ifdef _WIN32
    return MoveFileExW(from.c_str(), to.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)
               ? Written::Durable
               : Written::No;
#else
    const int fd = open(to.parent_path().c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return Written::No;
    }
    Written result = Written::No;
    if (std::rename(from.c_str(), to.c_str()) == 0) {
        result = fsync(fd) == 0 ? Written::Durable : Written::Renamed;
    }
    close(fd);
    return result;
#endif
}

/// Replaces the file with `bytes` in one step: the file is the old one or the new one, also
/// after a crash or a power loss.
Written WriteDurably(const std::filesystem::path& path, std::span<const u8> bytes) {
    std::filesystem::path temporary = path;
    temporary += ".tmp";
    {
        std::ofstream file{temporary, std::ios::binary | std::ios::trunc};
        file.write(reinterpret_cast<const char*>(bytes.data()),
                   static_cast<std::streamsize>(bytes.size()));
        file.close();
        if (!file) {
            return Written::No;
        }
    }
    if (!SyncFile(temporary)) {
        return Written::No;
    }
    return RenameDurably(temporary, path);
}

/// The packed frames of one host thread, before they go to the file. The memory is aligned to
/// FileAlign.
struct Chunk {
    struct Free {
        void operator()(u8* bytes) const {
            ::operator delete[](bytes, std::align_val_t{FileAlign});
        }
    };
    std::unique_ptr<u8[], Free> data{
        static_cast<u8*>(::operator new[](ChunkSize, std::align_val_t{FileAlign}))};
    u64 used{};
    /// Each frame in the buffer: its id and its place in the buffer.
    std::vector<std::pair<u32, u64>> frames;
};

/// The error code of the last failed system call on this thread: GetLastError on Windows,
/// errno elsewhere.
u32 LastSystemError() {
#ifdef _WIN32
    return static_cast<u32>(GetLastError());
#else
    return static_cast<u32>(errno);
#endif
}

/// "error <code>", or for code 0 a write that wrote less than asked and gave no error.
std::string SystemErrorText(u32 code) {
    return code != 0 ? fmt::format("error {}", code) : std::string{"a short write"};
}

/// A file of the store while frames go to it. The caller writes in order, one write at a
/// time. An unbuffered file (Windows only) goes to the disk and not to the system's file cache,
/// so a save does not fill the RAM with GiB of file pages. Each write to it must start and end
/// at a multiple of FileAlign and come from memory aligned to it. After a failed call, Error()
/// is the system's error code of it.
class DataFile {
public:
    DataFile() = default;
    DataFile(const DataFile&) = delete;
    DataFile& operator=(const DataFile&) = delete;
    ~DataFile() {
        Close();
    }

    /// Makes the file new and empty.
    bool Open(const std::filesystem::path& path, bool want_unbuffered) {
#ifdef _WIN32
        const auto create = [&](DWORD flags) {
            return CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | flags, nullptr);
        };
        if (want_unbuffered) {
            handle = create(FILE_FLAG_NO_BUFFERING);
            // The sectors of the volume must fit in FileAlign. Else, or when the volume does
            // not say, the file goes through the cache.
            FILE_STORAGE_INFO storage{};
            if (handle != INVALID_HANDLE_VALUE &&
                GetFileInformationByHandleEx(handle, FileStorageInfo, &storage,
                                             sizeof(storage)) &&
                storage.LogicalBytesPerSector != 0 &&
                FileAlign % storage.LogicalBytesPerSector == 0 &&
                storage.PhysicalBytesPerSectorForPerformance != 0 &&
                FileAlign % storage.PhysicalBytesPerSectorForPerformance == 0) {
                unbuffered = true;
                return true;
            }
            Close();
        }
        handle = create(0);
        if (handle == INVALID_HANDLE_VALUE) {
            error = LastSystemError();
            return false;
        }
        return true;
#else
        static_cast<void>(want_unbuffered);
        fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd < 0) {
            error = LastSystemError();
            return false;
        }
        return true;
#endif
    }

    /// Writes the bytes at the end of what the file has. A failed write moves no end: the next
    /// write starts at the same offset.
    bool Write(const u8* data, size_t size) {
#ifdef _WIN32
        // At the offset, as a retry after a failed write must be: the file pointer can stand
        // anywhere after a failure.
        OVERLAPPED at{};
        at.Offset = static_cast<DWORD>(end);
        at.OffsetHigh = static_cast<DWORD>(end >> 32);
        DWORD written = 0;
        if (!WriteFile(handle, data, static_cast<DWORD>(size), &written, &at)) {
            error = LastSystemError();
            return false;
        }
        if (written != size) {
            error = 0;
            return false;
        }
        end += size;
        return true;
#else
        u64 at = end;
        while (size != 0) {
            const ssize_t written = pwrite(fd, data, size, static_cast<off_t>(at));
            if (written < 0 && errno == EINTR) {
                continue;
            }
            if (written <= 0) {
                error = written < 0 ? LastSystemError() : 0;
                return false;
            }
            data += written;
            size -= static_cast<size_t>(written);
            at += static_cast<u64>(written);
        }
        end = at;
        return true;
#endif
    }

    bool Close() {
#ifdef _WIN32
        if (handle == INVALID_HANDLE_VALUE) {
            return true;
        }
        const bool closed = CloseHandle(handle);
        if (!closed) {
            error = LastSystemError();
        }
        handle = INVALID_HANDLE_VALUE;
        return closed;
#else
        if (fd < 0) {
            return true;
        }
        const bool closed = close(fd) == 0;
        if (!closed) {
            error = LastSystemError();
        }
        fd = -1;
        return closed;
#endif
    }

    [[nodiscard]] bool Unbuffered() const {
        return unbuffered;
    }

    /// The system's error code of the last failed call, 0 for a short write.
    [[nodiscard]] u32 Error() const {
        return error;
    }

private:
#ifdef _WIN32
    HANDLE handle = INVALID_HANDLE_VALUE;
#else
    int fd = -1;
#endif
    bool unbuffered = false;
    u64 end{};
    u32 error{};
};

/// An exclusive lock on a file that other processes see: two Lichii that run the same game
/// share the store, and one of them works on it at a time.
class FileLock {
public:
    FileLock() = default;
    FileLock(const FileLock&) = delete;
    FileLock& operator=(const FileLock&) = delete;
    FileLock(FileLock&& other) noexcept {
        *this = std::move(other);
    }
    FileLock& operator=(FileLock&& other) noexcept {
        if (this != &other) {
            Unlock();
#ifdef _WIN32
            handle = std::exchange(other.handle, INVALID_HANDLE_VALUE);
#else
            fd = std::exchange(other.fd, -1);
#endif
        }
        return *this;
    }
    ~FileLock() {
        Unlock();
    }

    bool TryLock(const std::filesystem::path& path, bool& busy) {
        busy = false;
#ifdef _WIN32
        handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                             OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            return false;
        }
        OVERLAPPED overlapped{};
        if (!LockFileEx(handle, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0,
                        &overlapped)) {
            busy = GetLastError() == ERROR_LOCK_VIOLATION;
            CloseHandle(handle);
            handle = INVALID_HANDLE_VALUE;
            return false;
        }
        return true;
#else
        fd = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
        if (fd < 0) {
            return false;
        }
        if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
            busy = errno == EWOULDBLOCK || errno == EINTR;
            close(fd);
            fd = -1;
            return false;
        }
        return true;
#endif
    }

    void Unlock() {
#ifdef _WIN32
        if (handle != INVALID_HANDLE_VALUE) {
            OVERLAPPED overlapped{};
            UnlockFileEx(handle, 0, 1, 0, &overlapped);
            CloseHandle(handle);
            handle = INVALID_HANDLE_VALUE;
        }
#else
        if (fd >= 0) {
            close(fd);
            fd = -1;
        }
#endif
    }

private:
#ifdef _WIN32
    HANDLE handle = INVALID_HANDLE_VALUE;
#else
    int fd = -1;
#endif
};

/// Frames of several host threads, each thread to a new file of the store of its own. A thread
/// fills a chunk and writes it whole to the end of its file with no lock: the writes of the
/// threads run at the same time, and each file grows in order (a write that bypasses the file
/// cache past the end of the written data makes NTFS write zeros up to it first).
class FrameWriter {
public:
    /// The file of worker w is path_of(w). It is made at the worker's first write.
    FrameWriter(size_t workers, std::function<std::filesystem::path(size_t)> path_of_)
        : path_of{std::move(path_of_)}, outs(workers) {}

    /// Room in the worker's chunk for a frame of `size` bytes: it writes the chunk first when
    /// the frame does not fit. The caller fills the room and calls Add.
    u8* Room(size_t worker, u64 size) {
        Out& out = outs[worker];
        if (ChunkSize - out.chunk.used < size) {
            Flush(out, worker);
        }
        return out.chunk.data.get() + out.chunk.used;
    }

    void Add(size_t worker, u32 frame, u64 size) {
        Chunk& chunk = outs[worker].chunk;
        chunk.frames.emplace_back(frame, chunk.used);
        chunk.used += size;
    }

    /// Writes what the worker's chunk holds.
    void Finish(size_t worker) {
        Flush(outs[worker], worker);
    }

    /// Closes the files. False when a create, a write or a close failed: Failure() then names
    /// the first one. The caller reads the results after it.
    bool Close() {
        for (size_t worker = 0; worker < outs.size(); ++worker) {
            Out& out = outs[worker];
            if (!out.file.Close()) {
                Fail(fmt::format("cannot close {}: {}", path_of(worker).filename().string(),
                                 SystemErrorText(out.file.Error())));
            }
        }
        return !failed.load();
    }

    /// The first failure, with the pack file and the system's error code. Empty for none.
    [[nodiscard]] std::string Failure() const {
        std::scoped_lock lock{failure_mutex};
        return failure;
    }

    [[nodiscard]] bool Failed() const {
        return failed.load(std::memory_order_relaxed);
    }

    /// The pending image or the frame table now owns these files.
    void ReleaseFiles() {
        for (auto& out : outs) {
            out.made = false;
        }
    }

    [[nodiscard]] std::vector<std::filesystem::path> Paths() const {
        std::vector<std::filesystem::path> paths;
        for (const auto& out : outs) {
            if (out.made) {
                paths.push_back(out.path);
            }
        }
        return paths;
    }

    /// The place of each frame of the worker in its file.
    [[nodiscard]] const std::vector<std::pair<u32, u64>>& Placed(size_t worker) const {
        return outs[worker].placed;
    }

    [[nodiscard]] u64 Bytes() const {
        u64 bytes = 0;
        for (const Out& out : outs) {
            bytes += out.bytes;
        }
        return bytes;
    }

    [[nodiscard]] u64 Writes() const {
        u64 writes = 0;
        for (const Out& out : outs) {
            writes += out.writes;
        }
        return writes;
    }

    [[nodiscard]] bool Unbuffered() const {
        return std::ranges::any_of(outs, [](const Out& out) { return out.file.Unbuffered(); });
    }

    WorkTime time;

private:
    struct Out {
        ~Out() {
            if (made) {
                file.Close();
                std::error_code ec;
                std::filesystem::remove(path, ec);
            }
        }

        std::filesystem::path path;
        Chunk chunk;
        DataFile file;
        bool made{};
        u64 bytes{};
        u64 writes{};
        std::vector<std::pair<u32, u64>> placed;
    };

    void Flush(Out& out, size_t worker) {
        if (out.chunk.used == 0) {
            return;
        }
        const auto begun = Clock::now();
        if (!out.made && !failed.load()) {
            out.path = path_of(worker);
            out.made = out.file.Open(out.path, true);
            if (!out.made) {
                Fail(fmt::format("cannot create {}: {}", path_of(worker).filename().string(),
                                 SystemErrorText(out.file.Error())));
            }
        }
        const u64 size = (out.chunk.used + FileAlign - 1) / FileAlign * FileAlign;
        std::memset(out.chunk.data.get() + out.chunk.used, 0, size - out.chunk.used);
        // After a failure the save fails: no more writes for it.
        if (out.made && !failed.load()) {
            Write(out, worker, size);
        }
        for (const auto& [frame, place] : out.chunk.frames) {
            out.placed.emplace_back(frame, out.bytes + place);
        }
        out.bytes += size;
        ++out.writes;
        out.chunk.frames.clear();
        out.chunk.used = 0;
        time.Add(begun, Clock::now());
    }

    /// Writes the chunk's first `size` bytes, and tries a failed write again WriteRetries
    /// times. Each failed try logs its error code.
    void Write(Out& out, size_t worker, u64 size) {
        const std::string name = path_of(worker).filename().string();
        for (u32 attempt = 0;; ++attempt) {
            const u32 injected = InjectedWriteFailure();
            if (injected == 0 && out.file.Write(out.chunk.data.get(), size)) {
                return;
            }
            const u32 code = injected != 0 ? injected : out.file.Error();
            LOG_WARNING(
                Core, "Save state pack {}: a write of {} bytes at {} failed ({}), try {} of {}",
                name, size, out.bytes, SystemErrorText(code), attempt + 1, WriteRetries + 1);
            if (attempt == WriteRetries) {
                Fail(fmt::format("cannot write {}: {} in {} tries", name, SystemErrorText(code),
                                 WriteRetries + 1));
                return;
            }
            std::this_thread::sleep_for(WriteRetryDelay);
        }
    }

    /// Fails the write. The first failure is kept and logged.
    void Fail(std::string text) {
        {
            std::scoped_lock lock{failure_mutex};
            if (failure.empty()) {
                LOG_ERROR(Core, "Save state pack: {}", text);
                failure = std::move(text);
            }
        }
        failed.store(true);
    }

    std::function<std::filesystem::path(size_t)> path_of;
    std::vector<Out> outs;
    std::atomic<bool> failed{false};
    mutable std::mutex failure_mutex;
    std::string failure;
};

/// The hash of each page that the store has, with its place: the index that a save looks up.
/// It has a lock for each of its shards, so the threads of a pass use it at the same time.
class PageIndex {
public:
    /// The place of the page with this hash. When the index lacks it, it takes make() as the
    /// page's place and returns no value.
    template <typename Make>
    std::optional<PageRef> FindOrInsert(const PageHash& hash, Make&& make) {
        Shard& shard = ShardOf(hash);
        std::scoped_lock lock{shard.mutex};
        Entry* const entry = Find(shard, hash);
        if (entry->Used()) {
            return PageRef{entry->frame, entry->Index()};
        }
        const PageRef ref = make();
        Place(shard, entry, hash, ref);
        return std::nullopt;
    }

    void Insert(const PageHash& hash, PageRef ref) {
        static_cast<void>(FindOrInsert(hash, [ref] { return ref; }));
    }

    /// Takes out every page whose frame dead(frame) names.
    template <typename Dead>
    void RemoveIf(Dead&& dead) {
        for (Shard& shard : shards) {
            std::scoped_lock lock{shard.mutex};
            std::vector<Entry> old = std::move(shard.slots);
            shard.slots.assign(old.size(), Entry{});
            shard.count = 0;
            for (const Entry& entry : old) {
                if (entry.Used() && !dead(entry.frame)) {
                    *FindFree(shard, entry.lo) = entry;
                    ++shard.count;
                }
            }
        }
    }

    void Clear() {
        for (Shard& shard : shards) {
            std::scoped_lock lock{shard.mutex};
            shard.slots = {};
            shard.count = 0;
        }
    }

    [[nodiscard]] u64 Pages() {
        u64 pages = 0;
        for (Shard& shard : shards) {
            std::scoped_lock lock{shard.mutex};
            pages += shard.count;
        }
        return pages;
    }

    [[nodiscard]] u64 Bytes() {
        u64 bytes = 0;
        for (Shard& shard : shards) {
            std::scoped_lock lock{shard.mutex};
            bytes += shard.slots.size() * sizeof(Entry);
        }
        return bytes;
    }

private:
    /// The shard has the top 8 bits of the hash, the entry 64 + 24 more: 96 bits tell two pages
    /// apart. `tag` has those 24 bits, the page's place in its frame (6 bits) and a bit that
    /// the entry is used.
    struct Entry {
        u64 lo{};
        u32 frame{};
        u32 tag{};

        [[nodiscard]] bool Used() const {
            return (tag & 1) != 0;
        }
        [[nodiscard]] u8 Index() const {
            return static_cast<u8>((tag >> 1) & 63);
        }
        [[nodiscard]] bool Is(const PageHash& hash) const {
            return lo == hash.lo && (tag >> 8) == HighBits(hash);
        }
    };
    static_assert(sizeof(Entry) == 16);

    static u32 HighBits(const PageHash& hash) {
        return static_cast<u32>(hash.hi >> 32) & 0xffffff;
    }

    struct Shard {
        std::mutex mutex;
        std::vector<Entry> slots; ///< A power of two of them, or none
        size_t count{};
    };

    Shard& ShardOf(const PageHash& hash) {
        return shards[hash.hi >> 56];
    }

    /// The entry of the hash, or the free entry where it goes. The shard has a free entry.
    static Entry* Find(Shard& shard, const PageHash& hash) {
        if (shard.slots.empty()) {
            shard.slots.resize(1024);
        }
        const size_t mask = shard.slots.size() - 1;
        for (size_t slot = hash.lo & mask;; slot = (slot + 1) & mask) {
            Entry& entry = shard.slots[slot];
            if (!entry.Used() || entry.Is(hash)) {
                return &entry;
            }
        }
    }

    /// The free entry where an entry with this `lo` goes, for a shard with no copy of it.
    static Entry* FindFree(Shard& shard, u64 lo) {
        const size_t mask = shard.slots.size() - 1;
        for (size_t slot = lo & mask;; slot = (slot + 1) & mask) {
            if (!shard.slots[slot].Used()) {
                return &shard.slots[slot];
            }
        }
    }

    static void Place(Shard& shard, Entry* entry, const PageHash& hash, PageRef ref) {
        *entry = {.lo = hash.lo,
                  .frame = ref.frame,
                  .tag = (HighBits(hash) << 8) | (u32{ref.index} << 1) | 1};
        ++shard.count;
        // At most 80% of the entries are used, so a look-up stays short.
        if (shard.count * 10 > shard.slots.size() * 8) {
            std::vector<Entry> old = std::move(shard.slots);
            shard.slots.assign(old.size() * 2, Entry{});
            for (const Entry& moved : old) {
                if (moved.Used()) {
                    *FindFree(shard, moved.lo) = moved;
                }
            }
        }
    }

    std::array<Shard, 256> shards;
};

/// A slot table: the ranges of memory and, for each 4 KiB page in them, zero or its hash and
/// its place in the store.
struct Table {
    StoreId store{};
    std::vector<MemoryRange> ranges;
    std::vector<u8> kinds;         ///< For each page
    std::vector<PageHash> hashes;  ///< For each stored page, in the order of the pages
    std::vector<u32> frames;       ///< The same
    std::vector<u8> indexes;       ///< The same
};

/// The bytes of a slot table, or none when it cannot be packed.
std::vector<u8> EncodeTable(const Table& table) {
    ByteWriter body;
    body.Put<u64>(table.ranges.size());
    for (const MemoryRange& range : table.ranges) {
        body.Put(range.offset);
        body.Put(range.size);
    }
    body.Put<u64>(table.kinds.size());
    body.PutBytes(table.kinds.data(), table.kinds.size());
    body.Put<u64>(table.hashes.size());
    body.PutBytes(table.hashes.data(), table.hashes.size() * sizeof(PageHash));
    body.PutBytes(table.frames.data(), table.frames.size() * sizeof(u32));
    body.PutBytes(table.indexes.data(), table.indexes.size());
    std::vector<u8> packed(ZSTD_compressBound(body.bytes.size()));
    const size_t size =
        ZSTD_compress(packed.data(), packed.size(), body.bytes.data(), body.bytes.size(), 1);
    if (ZSTD_isError(size)) {
        return {};
    }
    packed.resize(size);
    ByteWriter out;
    out.Put(TableMagic);
    out.Put(TableVersion);
    out.PutBytes(table.store.data(), table.store.size());
    out.Put<u64>(body.bytes.size());
    out.Put<u64>(packed.size());
    out.Put<u64>(Checksum(packed.data(), packed.size()));
    out.PutBytes(packed.data(), packed.size());
    return std::move(out.bytes);
}

std::optional<Table> DecodeTable(std::span<const u8> bytes) {
    ByteReader in{bytes};
    Table table;
    const u32 magic = in.Get<u32>();
    const u32 version = in.Get<u32>();
    in.GetBytes(table.store.data(), table.store.size());
    const u64 raw_size = in.Get<u64>();
    const u64 packed_size = in.Get<u64>();
    const u64 checksum = in.Get<u64>();
    if (!in.ok || magic != TableMagic || version != TableVersion || packed_size != in.Left() ||
        raw_size > (u64{1} << 32) ||
        Checksum(bytes.data() + in.at, packed_size) != checksum) {
        return std::nullopt;
    }
    std::vector<u8> raw(raw_size);
    if (ZSTD_decompress(raw.data(), raw.size(), bytes.data() + in.at, packed_size) != raw_size) {
        return std::nullopt;
    }
    ByteReader body{raw};
    const u64 range_count = body.Get<u64>();
    if (range_count > body.Left() / 16) {
        return std::nullopt;
    }
    table.ranges.resize(range_count);
    for (MemoryRange& range : table.ranges) {
        range.offset = body.Get<u64>();
        range.size = body.Get<u64>();
    }
    const u64 page_count = body.Get<u64>();
    if (page_count > body.Left()) {
        return std::nullopt;
    }
    table.kinds.resize(page_count);
    body.GetBytes(table.kinds.data(), page_count);
    const u64 stored = body.Get<u64>();
    if (stored > page_count || body.Left() != stored * (sizeof(PageHash) + sizeof(u32) + 1)) {
        return std::nullopt;
    }
    table.hashes.resize(stored);
    table.frames.resize(stored);
    table.indexes.resize(stored);
    body.GetBytes(table.hashes.data(), stored * sizeof(PageHash));
    body.GetBytes(table.frames.data(), stored * sizeof(u32));
    body.GetBytes(table.indexes.data(), stored);
    u64 pages_in_ranges = 0;
    u64 stored_kinds = 0;
    for (const MemoryRange& range : table.ranges) {
        pages_in_ranges += range.size / PageSize;
    }
    for (const u8 kind : table.kinds) {
        stored_kinds += kind == StoredPage ? 1 : 0;
    }
    if (!body.ok || pages_in_ranges != page_count || stored_kinds != stored) {
        return std::nullopt;
    }
    return table;
}

/// The blocks that page-aligned ranges are cut into, in order, with the number of the first
/// page of each.
struct Piece {
    u64 offset{};
    u64 size{};
    u64 first_page{};
};

std::vector<Piece> PiecesOf(std::span<const MemoryRange> ranges, MemoryRange keep = {}) {
    std::vector<Piece> pieces;
    u64 page = 0;
    const auto append = [&](u64 offset, u64 end) {
        while (offset < end) {
            const u64 size = (std::min)(BlockSize, end - offset);
            pieces.push_back({offset, size, page});
            page += size / PageSize;
            offset += size;
        }
    };
    for (const MemoryRange& range : ranges) {
        const u64 end = range.offset + range.size;
        const u64 first = (std::max)(range.offset, keep.offset);
        const u64 last = (std::min)(end, keep.offset + keep.size);
        if (first < last) {
            append(range.offset, first);
            page += (last - first) / PageSize;
            append(last, end);
        } else {
            append(range.offset, end);
        }
    }
    return pieces;
}

/// A memory.bin file can be a slot table, unreadable or in an unknown format.
struct TableFile {
    enum class Kind { Table, Unreadable, Other } kind{};
    std::vector<u8> bytes; ///< Of a table
};

TableFile ReadTableFile(const std::filesystem::path& path) {
    std::ifstream file{path, std::ios::binary};
    if (!file) {
        return {TableFile::Kind::Unreadable, {}};
    }
    u32 head[2]{};
    file.read(reinterpret_cast<char*>(head), sizeof(head));
    if (!file) {
        return {TableFile::Kind::Unreadable, {}};
    }
    if (head[0] == TableMagic && head[1] == TableVersion) {
        file.close();
        auto bytes = ReadWhole(path);
        if (!bytes) {
            return {TableFile::Kind::Unreadable, {}};
        }
        return {TableFile::Kind::Table, std::move(*bytes)};
    }
    return {TableFile::Kind::Other, {}};
}

std::string PackName(u32 pack) {
    return fmt::format("pack-{:08}.bin", pack);
}

struct StoreRegistry {
    std::mutex mutex;
    std::map<std::string, std::shared_ptr<MemoryStore>> stores;
    // A worker cannot join itself. The next worker to finish joins this one outside the lock.
    std::jthread finished;

    void Clear() {
        decltype(stores) old;
        std::jthread previous;
        std::scoped_lock lock{mutex};
        old.swap(stores);
        previous = std::move(finished);
    }

    ~StoreRegistry() {
        Clear();
    }
};

StoreRegistry& Registry() {
    static StoreRegistry registry;
    return registry;
}

} // Anonymous namespace

bool SyncStatePath(const std::filesystem::path& path) {
    return SyncFile(path);
}

void RenameStateFolder(const std::filesystem::path& from, const std::filesystem::path& to,
                       std::error_code& error) {
#ifdef _WIN32
    if (MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_WRITE_THROUGH)) {
        error.clear();
    } else {
        error = {static_cast<int>(GetLastError()), std::system_category()};
    }
#else
    std::filesystem::rename(from, to, error);
#endif
}

/// The store of a folder: its frames in pack files, the table of the frames, and in RAM the
/// index of its pages. One object for each folder in a process. Its lock (StoreGuard) is held
/// by a save from its write to Settle(), by a restore, by the build of the index and by a
/// cleanup.
class MemoryStore {
public:
    explicit MemoryStore(std::filesystem::path root_)
        : root{std::move(root_)}, folder{root / StoreFolder} {}

    ~MemoryStore() {
        if (cleaner.joinable()) {
            cleaner.request_stop();
            {
                std::scoped_lock lock{wake_mutex};
            }
            wake.notify_all();
            cleaner.join();
        }
    }

    /// Reads the store's files, once. The caller holds the lock.
    bool Open(std::string& error) {
        if (opened) {
            return true;
        }
        std::error_code ec;
        std::filesystem::create_directories(folder, ec);
        const auto previous_id = id;
        const auto id_bytes = ReadWhole(folder / "store.id", id.size());
        if (id_bytes && id_bytes->size() == id.size()) {
            std::memcpy(id.data(), id_bytes->data(), id.size());
        } else if (id_bytes || std::filesystem::exists(folder / "store.id", ec) || ec ||
                   std::filesystem::exists(folder / "frames.bin", ec) || ec) {
            error = fmt::format("the store {} has no id", folder.generic_string());
            return false;
        } else {
            std::random_device random;
            for (u8& byte : id) {
                byte = static_cast<u8>(random());
            }
            if (WriteDurably(folder / "store.id", id) != Written::Durable) {
                error = fmt::format("cannot make the store {}", folder.generic_string());
                return false;
            }
        }
        frames.clear();
        if (id != previous_id) {
            packs.clear();
            bad_frames.clear();
            unavailable.clear();
        } else {
            for (auto& [number, pack] : packs) {
                pack.ResetExtent();
            }
        }
        revision = 0;
        frame_limit = 0;
        next_pack = 1;
        if (std::filesystem::exists(folder / "frames.bin", ec) || ec) {
            const auto bytes = ReadWhole(folder / "frames.bin", MaxFrameTableBytes);
            if (!bytes || !DecodeFrames(*bytes)) {
                frames.clear();
                error = fmt::format("the frame table of the store {} cannot be read",
                                    folder.generic_string());
                return false;
            }
        }
        TrimPacks(true);
        if (revision == 0) {
            std::vector<std::filesystem::path> tables;
            if (!FindTables(tables) || !tables.empty()) {
                error = "slot tables exist without a frame table";
                return false;
            }
        }
        // A new file gets a number that no file and no frame has. Files that no frame names
        // (of a save that a crash cut) are left to a cleanup, which checks the slot tables.
        for (const auto& entry : std::filesystem::directory_iterator{folder, ec}) {
            const std::string name = entry.path().filename().string();
            unsigned pack = 0;
            if (std::sscanf(name.c_str(), "pack-%u.bin", &pack) == 1 && name == PackName(pack)) {
                next_pack = (std::max)(next_pack, static_cast<u32>(pack) + 1);
            } else if (entry.path().extension() == ".tmp") {
                std::filesystem::remove(entry.path(), ec);
            }
        }
        if (ec) {
            error = fmt::format("cannot list the store {}", folder.generic_string());
            return false;
        }
#ifndef _WIN32
        // The frontend can create several ancestors before it takes the slot lock.
        if (revision == 0) {
            for (auto path = root; !path.empty(); path = path.parent_path()) {
                if (!SyncFolderNames(path)) {
                    error = fmt::format("cannot sync {}", path.generic_string());
                    return false;
                }
                if (path == path.root_path()) {
                    break;
                }
            }
        }
#endif
        opened = true;
        return true;
    }

    /// Drops what the store has in RAM: the next use reads its files again. The caller holds
    /// the lock.
    void Forget() {
        opened = false;
        frames.clear();
        index.Clear();
        index_ready = false;
    }

    // A replacement can have the same revision. Compare the complete small frame table,
    // including its header, and the independent store id under the file lock.
    bool CheckRevision(bool maintenance) {
        ++lock_number;
        if (!opened) {
            return true;
        }
        const auto identity = ReadWhole(folder / "store.id", id.size());
        if (!identity || identity->size() != id.size()) {
            return false;
        }
        const bool replaced = !std::ranges::equal(*identity, id);
        const auto bytes = ReadWhole(folder / "frames.bin", MaxFrameTableBytes);
        if (!bytes) {
            std::error_code ec;
            if (revision != 0 || std::filesystem::exists(folder / "frames.bin", ec) || ec) {
                return false;
            }
        }
        const bool changed =
            bytes && (revision == 0 || Checksum(bytes->data(), bytes->size()) != table_hash);
        if (replaced || changed) {
            Forget();
            return !replaced || !maintenance;
        }
        return true;
    }

    // A pack is immutable. Check it once under this lock, only if this table uses it.
    bool CheckPack(u32 number, bool* changed = nullptr, u64 required_end = 0) {
        auto& pack = packs.at(number);
        if (pack.checked != lock_number) {
            pack.checked = lock_number;
            pack.readable = 0;
            std::error_code ec;
            const auto path = PackPath(number);
            const auto size = std::filesystem::file_size(path, ec);
            if (!ec) {
                const auto time = static_cast<s64>(
                    std::filesystem::last_write_time(path, ec).time_since_epoch().count());
                if (!ec && std::ifstream{path, std::ios::binary}) {
                    if (pack.time && time != pack.time) {
                        pack.verified.emplace();
                        pack.unchecked = pack.pages;
                    }
                    pack.time = time;
                    pack.readable = size;
                }
            }
            if (pack.readable < pack.end) {
                if (unavailable.insert(number).second) {
                    index_ready = false;
                }
            } else if (unavailable.erase(number)) {
                index_ready = false;
            }
        }
        if (changed && pack.verified) {
            *changed = true;
        }
        return pack.readable >= (required_end ? required_end : pack.end);
    }

    void MarkFailed(u32 number, bool damaged) {
        auto& frame = frames.at(number);
        frame.damaged |= damaged;
        frame.skip_reuse = true;
        index_ready = false;
        bad_frames[number] = frame.damaged;
        auto& pack = packs.at(frame.pack);
        if (!pack.verified && damaged) {
            pack.verified.emplace();
            pack.unchecked = pack.pages;
        }
        if (pack.verified) {
            auto& mask = (*pack.verified)[number];
            pack.unchecked += std::popcount(std::exchange(mask, u64{0}));
        }
    }

    // After a timestamp change, check only the pages this slot uses. Other slots can
    // reference different pages in the same frame, so remember each checked page.
    bool VerifyChanges(const Table& table, std::stop_token stop) {
        std::map<std::pair<u32, u32>, std::vector<size_t>> pending;
        for (size_t i = 0; i < table.frames.size(); ++i) {
            if (i % BlockPages == 0 && stop.stop_requested()) {
                return false;
            }
            const u32 number = table.frames[i];
            const u32 pack = frames.at(number).pack;
            auto& verified = packs.at(pack).verified;
            if (verified && !((*verified)[number] & (u64{1} << table.indexes[i]))) {
                pending[{pack, number}].push_back(i);
            }
        }
        if (pending.empty()) {
            return true;
        }
        std::unique_ptr<ZSTD_DCtx, DecompressFree> context{ZSTD_createDCtx()};
        if (!context) {
            return false;
        }
        std::vector<u8> stored(BlockSize + sizeof(FrameHeader));
        std::vector<u8> decoded(BlockSize);
        u32 current = 0;
        std::ifstream file;
        for (const auto& [key, pages] : pending) {
            if (stop.stop_requested()) {
                return false;
            }
            const u32 number = key.second;
            Frame& frame = frames.at(number);
            if (frame.pack != current) {
                current = frame.pack;
                file = std::ifstream{PackPath(current), std::ios::binary};
            }
            file.seekg(static_cast<std::streamoff>(frame.offset));
            file.read(reinterpret_cast<char*>(stored.data()), frame.size);
            if (!file || !DecodeFrame(number, frame, stored.data(), decoded.data(), context.get())) {
                MarkFailed(number, static_cast<bool>(file));
                return false;
            }
            auto& pack = packs.at(current);
            auto& verified = pack.verified->at(number);
            for (const auto i : pages) {
                const u8 page = table.indexes[i];
                if (HashPage(decoded.data() + page * PageSize) != table.hashes[i]) {
                    MarkFailed(number, true);
                    return false;
                }
                const u64 mask = u64{1} << page;
                if (!(verified & mask)) {
                    verified |= mask;
                    --pack.unchecked;
                }
            }
            if (frame.skip_reuse && std::popcount(verified) == frame.pages) {
                bad_frames.erase(number);
                frame.damaged = false;
                frame.skip_reuse = false;
                index_ready = false;
            }
            if (pack.unchecked == 0) {
                pack.verified.reset();
            }
        }
        return true;
    }

    bool CheckReferences(const Table& table, std::stop_token stop = {}) {
        bool changed = false;
        u32 last = NoFrame;
        u16 pages = 0;
        for (size_t i = 0; i < table.frames.size(); ++i) {
            const u32 frame = table.frames[i];
            if (last != frame) {
                const auto it = frames.find(frame);
                if (it == frames.end()) {
                    return false;
                }
                const auto& info = it->second;
                if (!CheckPack(info.pack, &changed, info.offset + info.size) ||
                    (info.damaged && !packs.at(info.pack).verified)) {
                    return false;
                }
                pages = info.pages;
                last = frame;
            }
            if (table.indexes[i] >= pages) {
                return false;
            }
        }
        return !changed || (VerifyChanges(table, stop) && !stop.stop_requested());
    }

    /// The index from the slot tables under the root. The caller holds the lock.
    bool BuildIndex() {
        // A retry can write fresh pages if a missing pack has not returned.
        for (auto it = unavailable.begin(); it != unavailable.end();) {
            const u32 number = *it++;
            CheckPack(number);
        }
        if (index_ready) {
            return true;
        }
        index.Clear();
        std::vector<std::filesystem::path> tables;
        if (!FindTables(tables)) {
            return false;
        }
        std::vector<std::optional<Table>> decoded(tables.size());
        ParallelFor(tables.size(), [&](size_t i, size_t) {
            if (const TableFile file = ReadTableFile(tables[i]);
                file.kind == TableFile::Kind::Table) {
                decoded[i] = DecodeTable(file.bytes);
            }
        });
        for (const std::optional<Table>& table : decoded) {
            if (!table || table->store != id) {
                continue;
            }
            const size_t count = table->hashes.size();
            constexpr size_t Part = 1 << 16;
            ParallelFor((count + Part - 1) / Part, [&](size_t part, size_t) {
                const size_t end = (std::min)(count, (part + 1) * Part);
                for (size_t i = part * Part; i < end; ++i) {
                    const u32 frame = table->frames[i];
                    if (Uses(frame, table->indexes[i])) {
                        index.Insert(table->hashes[i], {frame, table->indexes[i]});
                    }
                }
            });
        }
        index_ready = true;
        return true;
    }

    /// True when the store has the frame and the frame has the page.
    [[nodiscard]] bool Uses(u32 frame, u8 page) const {
        const auto it = frames.find(frame);
        if (it == frames.end() || it->second.skip_reuse || page >= it->second.pages) {
            return false;
        }
        const auto& info = it->second;
        return unavailable.empty() || !unavailable.contains(info.pack) ||
               info.offset + info.size <= packs.at(info.pack).readable;
    }

    /// Writes the table of the frames. The caller holds the lock.
    Written SaveFrames(const Table* table = nullptr, u32 compacted = 0,
                       std::stop_token stop = {}) {
        ByteWriter records;
        records.Put(static_cast<u32>(frames.size()));
        // A process can keep the old timestamps and frame errors across a cleanup.
        records.Put(frame_limit);
        records.Put(next_pack);
        for (auto& [number, pack] : packs) {
            pack.ResetExtent();
        }
        for (const auto& [frame, info] : frames) {
            packs[info.pack].Include(frame, info);
            records.Put(frame);
            records.Put(info.pack);
            records.Put(info.offset);
            records.Put(info.size);
            records.Put(info.pages);
            records.Put(info.kind);
            records.Put(u8{0});
        }
        TrimPacks();
        if ((table && !CheckReferences(*table, stop)) || (compacted && !CheckPack(compacted))) {
            return Written::No;
        }
        // A new process must still compare the times we saw when we wrote these packs.
        // An older store may have packs whose time no process has recorded yet.
        for (const auto& [number, pack] : packs) {
            if (pack.time) {
                records.Put(number);
                records.Put(*pack.time);
                records.Put(static_cast<u8>(pack.verified.has_value()));
            }
        }
        ByteWriter out;
        out.Put(FramesMagic);
        out.Put(FramesVersion);
        out.Put(revision + 1);
        out.PutBytes(id.data(), id.size());
        out.Put<u64>(Checksum(records.bytes.data(), records.bytes.size()));
        out.PutBytes(records.bytes.data(), records.bytes.size());
        if (out.bytes.size() > MaxFrameTableBytes) {
            return Written::No;
        }
        const Written written = WriteDurably(folder / "frames.bin", out.bytes);
        if (written != Written::No) {
            ++revision;
            table_hash = Checksum(out.bytes.data(), out.bytes.size());
        }
        return written;
    }

    [[nodiscard]] std::filesystem::path PackPath(u32 pack) const {
        return folder / PackName(pack);
    }

    /// The bytes of the store's files.
    [[nodiscard]] u64 Bytes() const {
        u64 bytes = 0;
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator{folder, ec}) {
            const u64 size = entry.file_size(ec);
            bytes += ec ? 0 : size;
        }
        return bytes;
    }

    /// Every slot table under the root, the store's folder left out, and when `folders` is
    /// given every folder that the scan looked in. False when the folders cannot be listed.
    bool FindTables(std::vector<std::filesystem::path>& tables,
                    std::vector<std::filesystem::path>* folders = nullptr) const {
        std::error_code ec;
        std::filesystem::recursive_directory_iterator it{root, ec};
        if (ec) {
            return false;
        }
        // Every step is checked: a scan that stops early would miss tables.
        for (const std::filesystem::recursive_directory_iterator end; it != end;) {
            if (it->path().filename() == StoreFolder) {
                it.disable_recursion_pending();
            } else {
                if (it.depth() >= 3) {
                    it.disable_recursion_pending();
                } else if (folders != nullptr) {
                    // As the walk: a link is not followed.
                    const bool is_folder = std::filesystem::is_directory(it->symlink_status(ec));
                    if (ec) {
                        return false;
                    }
                    if (is_folder) {
                        folders->push_back(it->path());
                    }
                }
                if (it->path().filename() == TableName) {
                    const bool regular = it->is_regular_file(ec);
                    if (ec) {
                        return false;
                    }
                    if (regular) {
                        tables.push_back(it->path());
                    }
                }
            }
            it.increment(ec);
            if (ec) {
                return false;
            }
        }
        return true;
    }

    /// Builds the index on the store's host thread, so that the next save finds it in RAM.
    void PrepareLater() {
        Schedule(true);
    }

    void CleanUpLater() noexcept {
        Schedule(false);
    }

    /// With the registry locked. A worker finishes its last job and releases the store.
    bool ReleaseOnWorker() {
        std::scoped_lock lock{wake_mutex};
        if (!cleaner.joinable()) {
            if (!wanted && !prepare_wanted) {
                return false;
            }
            if (!TryStart(cleaner, [this](std::stop_token stop) { CleanerLoop(stop); })) {
                return true;
            }
        }
        retiring = true;
        wake.notify_all();
        return true;
    }

    bool DeferIfRetiring() {
        if (!retiring) {
            return false;
        }
        std::scoped_lock lock{wake_mutex};
        if (!retiring) {
            return false;
        }
        // A reopen schedules both jobs, even if it cancels retirement before we exit.
        prepare_asked = false;
        return true;
    }

    std::atomic<bool> retiring{}; ///< A new user of this root cancels its release.

    /// Takes out the frames that no slot table uses, and writes the frames that are still used
    /// in a file that is mostly unused to a new file. False when it did not run to the end, for
    /// example because a save came meanwhile: the next one runs again.
    bool CleanUp(std::stop_token stop);

    /// Reads the files and builds the index, under the lock.
    void Prepare(std::stop_token stop);

    const std::filesystem::path root;
    const std::filesystem::path folder;
    std::mutex mutex;
    bool opened{};
    StoreId id{};
    Common::unordered_map<u32, Frame> frames;
    u32 frame_limit{}; ///< First unused id above all live frames
    u32 next_pack{1};
    PageIndex index;
    bool index_ready{};
    /// The revision of the frame table that the store has in RAM. Each write of the frame table,
    /// in any process, makes it one more.
    u64 revision{};
    u64 table_hash{};
    u64 lock_number{};
    struct Pack {
        u64 end{};
        u64 checked{};
        u64 readable{};
        std::optional<s64> time;
        std::optional<std::unordered_map<u32, u64>> verified;
        u32 pages{};
        u32 unchecked{};

        void ResetExtent() {
            end = 0;
            pages = 0;
            unchecked = 0;
        }

        void Include(u32 number, const Frame& frame) {
            end = (std::max)(end, frame.offset + frame.size);
            pages += frame.pages;
            if (verified) {
                unchecked += frame.pages - std::popcount((*verified)[number]);
            }
        }
    };
    std::unordered_map<u32, Pack> packs;
    std::unordered_set<u32> unavailable;
    std::unordered_map<u32, bool> bad_frames; ///< True for corruption, false for a read error
    /// Saves and restores of this process that wait for the lock: a cleanup gives it to them.
    std::atomic<int> waiting{};

private:
    void TrimPacks(bool opening = false) {
        for (auto it = packs.begin(); it != packs.end();) {
            if (it->second.end == 0) {
                unavailable.erase(it->first);
                it = packs.erase(it);
                continue;
            }
            auto& pack = it->second;
            if (opening && !pack.time) {
                // Older stores carry no timestamp. Check each page before its first reuse.
                pack.verified.emplace();
                pack.unchecked = pack.pages;
            } else if (pack.unchecked == 0) {
                pack.verified.reset();
            }
            ++it;
        }
    }

    bool DecodeFrames(std::span<const u8> bytes) {
        ByteReader in{bytes};
        const u32 magic = in.Get<u32>();
        const u32 version = in.Get<u32>();
        const u64 file_revision = in.Get<u64>();
        StoreId file_id{};
        in.GetBytes(file_id.data(), file_id.size());
        // Slots require the same build, but new saves share the store of earlier builds.
        const bool legacy = version == 1;
        const u32 old_limit = legacy ? in.Get<u32>() : 0;
        const u32 old_used = legacy ? in.Get<u32>() : 0;
        const u64 checksum = in.Get<u64>();
        const auto records = bytes.subspan(in.at);
        const u32 used = legacy ? old_used : in.Get<u32>();
        const u32 limit = legacy ? old_limit : in.Get<u32>();
        const u32 pack_limit = legacy ? ~u32{0} : in.Get<u32>();
        constexpr size_t RecordSize = 24;
        constexpr size_t StampSize = sizeof(u32) + sizeof(s64) + sizeof(u8);
        const u64 frame_bytes = u64{used} * RecordSize;
        if (!in.ok || magic != FramesMagic || (!legacy && version != FramesVersion) ||
            file_id != id || file_revision == 0 || used > limit || pack_limit == 0 ||
            in.Left() < frame_bytes || (in.Left() - frame_bytes) % StampSize != 0 ||
            (in.Left() - frame_bytes) / StampSize > (legacy ? 0 : used) ||
            Checksum(records.data(), records.size()) != checksum) {
            return false;
        }
        frames.reserve(used);
        for (u32 i = 0; i < used; ++i) {
            const u32 frame = in.Get<u32>();
            Frame info;
            info.pack = in.Get<u32>();
            info.offset = in.Get<u64>();
            info.size = in.Get<u32>();
            info.pages = in.Get<u16>();
            info.kind = static_cast<FrameKind>(in.Get<u8>());
            const u8 reserved = in.Get<u8>();
            const u64 raw = u64{info.pages} * PageSize;
            if (frame >= limit || reserved != 0 || info.pack == 0 || info.pack >= pack_limit ||
                info.pages == 0 || info.pages > BlockPages || info.size <= sizeof(FrameHeader) ||
                info.size > sizeof(FrameHeader) + raw || info.offset > ~u64{0} - info.size ||
                (info.kind == FrameKind::Raw ? info.size != sizeof(FrameHeader) + raw
                                             : info.kind != FrameKind::Zstd)) {
                return false;
            }
            packs[info.pack].Include(frame, info);
            if (!frames.emplace(frame, info).second) {
                return false;
            }
            frame_limit = (std::max)(frame_limit, frame + 1);
            next_pack = (std::max)(next_pack, info.pack + 1);
        }
        while (in.Left() != 0) {
            const auto it = packs.find(in.Get<u32>());
            const s64 time = in.Get<s64>();
            const u8 pending = in.Get<u8>();
            if (it == packs.end() || it->second.end == 0 || pending > 1) {
                return false;
            }
            auto& pack = it->second;
            if (!pack.time) {
                pack.time = time;
            }
            if (pending && !pack.verified) {
                pack.verified.emplace();
                pack.unchecked = pack.pages;
            }
        }
        if (!legacy) {
            frame_limit = limit;
            next_pack = pack_limit;
        }
        // Compaction moves a frame without changing its id.
        std::erase_if(bad_frames, [&](const auto& entry) {
            const auto it = frames.find(entry.first);
            if (it == frames.end()) {
                return true;
            }
            it->second.damaged = entry.second;
            it->second.skip_reuse = true;
            return false;
        });
        table_hash = Checksum(bytes.data(), bytes.size());
        revision = file_revision;
        return in.ok;
    }

    void Schedule(bool prepare) noexcept {
        std::scoped_lock lock{wake_mutex};
        if (prepare) {
            // A previous process may have stopped during its cleanup delay.
            wanted |= !prepare_asked;
            prepare_wanted |= !prepare_asked;
        } else {
            wanted = true;
        }
        if (!cleaner.joinable() &&
            !TryStart(cleaner, [this](std::stop_token stop) { CleanerLoop(stop); })) {
            return;
        }
        if (prepare_wanted) {
            prepare_asked = true;
        }
        wake.notify_all();
    }

    void CleanerLoop(std::stop_token stop) {
        using namespace std::chrono_literals;
        while (!stop.stop_requested()) {
            bool prepare = false;
            {
                std::unique_lock lock{wake_mutex};
                wake.wait(lock, stop, [this] { return wanted || prepare_wanted || retiring; });
                prepare = prepare_wanted;
                prepare_wanted = false;
            }
            if (prepare) {
                try {
                    Prepare(stop);
                } catch (...) {
                    std::scoped_lock lock{wake_mutex};
                    prepare_asked = false;
                }
            }
            {
                std::unique_lock lock{wake_mutex};
                if (!wanted && retiring) {
                    lock.unlock();
                    auto& registry = Registry();
                    std::shared_ptr<MemoryStore> self;
                    std::jthread previous;
                    std::scoped_lock both{registry.mutex, wake_mutex};
                    // The root can reopen and queue work before both locks are held.
                    if (!retiring || wanted || prepare_wanted) {
                        continue;
                    }
                    const auto it = std::ranges::find_if(registry.stores, [this](const auto& item) {
                        return item.second.get() == this;
                    });
                    if (it != registry.stores.end() && it->second.get() == this) {
                        self = std::move(it->second);
                        registry.stores.erase(it);
                        previous = std::exchange(registry.finished, std::move(cleaner));
                    }
                    return;
                }
                if (!wanted) {
                    continue;
                }
                wanted = false;
            }
            // The game runs first: the cleanup comes a few seconds after the save.
            {
                std::unique_lock lock{wake_mutex};
                wake.wait_for(lock, stop, 3s, [this] { return retiring.load(); });
            }
            if (stop.stop_requested()) {
                return;
            }
            try {
                CleanUp(stop);
            } catch (...) {
                // A later save schedules cleanup again.
            }
        }
    }

    std::mutex wake_mutex;
    std::condition_variable_any wake;
    bool wanted{};
    bool prepare_wanted{};
    bool prepare_asked{}; ///< Once for each store object
    std::jthread cleaner;
};

/// The store's lock in this process and the lock file that other processes see. On taking it,
/// the store reads its files again when another process changed them.
class StoreGuard {
public:
    StoreGuard() = default;

    /// `cleanup`: the holder gives the lock to a save or a restore that waits for it. A guard
    /// of a thread that holds the store's lock already is that lock again.
    enum class Wait { Bounded, UntilStop, Once };

    explicit StoreGuard(MemoryStore& store_, bool cleanup = false, Wait wait = Wait::Bounded,
                        std::stop_token stop = {}) : store{&store_} {
        if (std::ranges::find(Held(), store) != Held().end()) {
            nested = true;
            return;
        }
        using namespace std::chrono_literals;
        const auto deadline = Clock::now() + 1s;
        std::error_code ec;
        std::filesystem::create_directories(store->folder, ec);
        if (ec) {
            return;
        }
        const auto path = store->folder / "lock";
        if (!cleanup) {
            ++store->waiting;
        }
        lock = std::unique_lock{store->mutex, std::defer_lock};
        while (!stop.stop_requested()) {
            if (lock.try_lock()) {
                bool busy{};
                file_locked = file.TryLock(path, busy);
                if (file_locked) {
                    break;
                }
                lock.unlock();
                // Shutdown joins the foreground action. Never wait for another process there.
                if (!busy || wait != Wait::UntilStop) {
                    break;
                }
            }
            if (wait == Wait::Once ||
                (Clock::now() >= deadline && (wait == Wait::Bounded || store->DeferIfRetiring()))) {
                break;
            }
            std::this_thread::sleep_for(wait == Wait::UntilStop ? 25ms : 5ms);
        }
        if (!cleanup) {
            --store->waiting;
        }
        if (!file_locked) {
            return;
        }
        if (!store->CheckRevision(cleanup)) {
            Unlock();
            return;
        }
        Held().push_back(store);
    }

    StoreGuard(StoreGuard&& other) noexcept {
        *this = std::move(other);
    }
    StoreGuard& operator=(StoreGuard&& other) noexcept {
        if (this != &other) {
            Unlock();
            store = std::exchange(other.store, nullptr);
            lock = std::move(other.lock);
            file = std::move(other.file);
            file_locked = std::exchange(other.file_locked, false);
            nested = std::exchange(other.nested, false);
        }
        return *this;
    }
    ~StoreGuard() {
        Unlock();
    }

    /// False when the lock file could not be locked: the caller does not use the store then.
    [[nodiscard]] bool Locked() const {
        return nested || (lock.owns_lock() && file_locked);
    }

    void Unlock() {
        if (lock.owns_lock()) {
            if (file_locked) {
                std::erase(Held(), store);
            }
            file.Unlock();
            file_locked = false;
            lock.unlock();
        }
        nested = false;
    }

private:
    /// The stores whose lock this thread holds.
    static std::vector<const MemoryStore*>& Held() {
        thread_local std::vector<const MemoryStore*> held;
        return held;
    }

    MemoryStore* store{};
    std::unique_lock<std::mutex> lock;
    FileLock file;
    bool file_locked{};
    bool nested{};
};

namespace {

std::filesystem::path StoreKey(const std::filesystem::path& root) {
    std::error_code ec;
    std::filesystem::path key = std::filesystem::weakly_canonical(root, ec);
    return ec ? root : key;
}

std::shared_ptr<MemoryStore> StoreAt(const std::filesystem::path& root) {
    const auto key = StoreKey(root);
    auto& registry = Registry();
    std::scoped_lock lock{registry.mutex};
    auto& store = registry.stores[key.generic_string()];
    if (!store) {
        store = std::make_shared<MemoryStore>(key);
    }
    if (store->retiring.exchange(false)) {
        store->PrepareLater();
    }
    return store;
}

/// The store of a slot table: "#store" next to the table's folder or up to two folders above.
std::shared_ptr<MemoryStore> StoreForTable(const std::filesystem::path& table, std::string& error) {
    std::filesystem::path folder = table.parent_path();
    std::error_code ec;
    for (int up = 0; up < 3 && !folder.empty(); ++up) {
        if (std::filesystem::is_regular_file(folder / StoreFolder / "store.id", ec)) {
            return StoreAt(folder);
        }
        folder = folder.parent_path();
    }
    error = fmt::format("the store of {} is not there", table.generic_string());
    return nullptr;
}

/// Reads a slot table and checks it against its store: the store has every page of it, and
/// every range fits in a buffer of `memory_size` bytes. The caller holds the store's lock.
std::optional<Table> ReadTable(MemoryStore& store, const std::filesystem::path& path,
                               u64 memory_size, std::string& error) {
    const TableFile file = ReadTableFile(path);
    if (file.kind == TableFile::Kind::Unreadable) {
        error = fmt::format("cannot read {}", path.generic_string());
        return std::nullopt;
    }
    auto table = file.kind == TableFile::Kind::Table ? DecodeTable(file.bytes) : std::nullopt;
    if (!table) {
        error = fmt::format("{} is not a slot table of this build, or it is damaged",
                            path.generic_string());
        return std::nullopt;
    }
    if (table->store != store.id) {
        error = fmt::format("{} is of another store than {}", path.generic_string(),
                            store.folder.generic_string());
        return std::nullopt;
    }
    for (const MemoryRange& range : table->ranges) {
        if (range.offset > memory_size || range.size > memory_size - range.offset ||
            range.offset % PageSize != 0 || range.size % PageSize != 0) {
            error = fmt::format("the ranges of {} do not fit this memory", path.generic_string());
            return std::nullopt;
        }
    }
    if (!store.CheckReferences(*table)) {
        error = fmt::format("the store {} lacks pages of {}", store.folder.generic_string(),
                            path.generic_string());
        return std::nullopt;
    }
    return table;
}

} // Anonymous namespace

struct MemoryStoreLock::State {
    std::shared_ptr<MemoryStore> store;
    StoreGuard guard;
    std::filesystem::path path;
    std::optional<Table> table;
    u64 memory_size{};
    u64 revision{};
};

MemoryStoreLock::MemoryStoreLock(const std::filesystem::path& table)
    : state{std::make_unique<State>()} {
    std::string error;
    state->path = table;
    state->store = StoreForTable(table, error);
    if (state->store) {
        state->guard = StoreGuard{*state->store};
    }
}

MemoryStoreLock::~MemoryStoreLock() = default;

bool MemoryStoreLock::Usable() const {
    return state->store && state->guard.Locked();
}

struct PendingImage::State {
    std::shared_ptr<MemoryStore> store;
    /// Held from the write to Settle(): a cleanup in any process finds every slot table then.
    StoreGuard guard;
    Table table;
    std::vector<std::filesystem::path> packs; ///< The files that the write made
    bool prepared{};
    bool attempted{}; ///< A write began: its pack and its pages in the index go on a failure
    bool written{};   ///< The write ended well: a commit can follow
    /// The frame table names the pack: it stays, also when the commit fails after that.
    bool frames_published{};
    bool committed{};
    bool settled{};
    double index_ms{};
};

struct ImageAccess {
    static PendingImage::State& Of(PendingImage& pending) {
        return *pending.state;
    }
};

PendingImage::PendingImage() : state{std::make_unique<State>()} {}

PendingImage::~PendingImage() {
    if (state->attempted && !state->committed) {
        // A write with no commit: the index has its pages, and a slot table has none of them.
        if (!state->frames_published) {
            std::error_code ec;
            for (const auto& path : state->packs) {
                std::filesystem::remove(path, ec);
            }
        }
        state->store->Forget();
    }
    state->guard.Unlock();
    Settle();
}

void PendingImage::Settle() {
    if (!state->committed || state->settled) {
        return;
    }
    state->settled = true;
    state->guard.Unlock();
    state->store->CleanUpLater();
}

bool PrepareMemoryImage(const std::filesystem::path& store_root, PendingImage& pending,
                        std::string& error) {
    auto& state = ImageAccess::Of(pending);
    if (state.store) {
        error = "a pending image is prepared once";
        return false;
    }
    // Only a whole preparation counts: a failed one leaves the pending image of no use.
    state.store = StoreAt(store_root);
    MemoryStore& store = *state.store;
    state.guard = StoreGuard{store};
    // From here a failure leaves the pending image with the lock: its end drops what the
    // store has in RAM and the new file.
    if (!state.guard.Locked()) {
        error = fmt::format("cannot lock the store {}", store.folder.generic_string());
        return false;
    }
    if (!store.Open(error)) {
        return false;
    }
    const auto index_start = Clock::now();
    const bool index_was_ready = store.index_ready;
    if (!store.BuildIndex()) {
        error = fmt::format("cannot list the slot tables in {}", store_root.generic_string());
        return false;
    }
    state.index_ms = index_was_ready ? 0.0 : MsSince(index_start);
    state.prepared = true;
    return true;
}

bool WriteMemoryImage(const std::filesystem::path& store_root, const u8* base,
                      std::span<const MemoryRange> ranges, PendingImage& pending,
                      MemoryImageStats& stats, std::string& error,
                      const BlockSnapshot* snapshot, Progress* progress) {
    const auto start = Clock::now();
    const u64 faults_before = GetProcessPageFaults();
    stats = {};
    auto& state = ImageAccess::Of(pending);
    if (state.attempted) {
        error = "a pending image is used once";
        return false;
    }
    for (const MemoryRange& range : ranges) {
        if (range.offset % PageSize != 0 || range.size % PageSize != 0) {
            error = "a range of memory is not made of whole pages";
            return false;
        }
    }
    if (!state.store && !PrepareMemoryImage(store_root, pending, error)) {
        return false;
    }
    if (!state.prepared || !state.guard.Locked() || state.store != StoreAt(store_root)) {
        error = "the pending image was not prepared for this store";
        return false;
    }
    state.attempted = true;
    MemoryStore& store = *state.store;
    stats.times.index_ms = state.index_ms;

    const std::vector<Piece> pieces = PiecesOf(ranges);
    Table& table = state.table;
    table.store = store.id;
    table.ranges.assign(ranges.begin(), ranges.end());
    const u64 page_count = pieces.empty() ? 0 : pieces.back().first_page + pieces.back().size / PageSize;
    table.kinds.assign(page_count, ZeroPage);
    std::vector<PageHash> hashes(page_count);
    std::vector<PageRef> refs(page_count);

    const size_t workers = (std::min)(WorkerCount(), pieces.size());
    const size_t writers = (std::max<size_t>)(workers, 1);
    // A file of the store for each thread: numbers first_pack to first_pack + writers - 1.
    if (pieces.size() > NoFrame - store.frame_limit || writers > ~u32{0} - store.next_pack) {
        error = "the store has no free frame or pack numbers";
        return false;
    }
    const u32 first_pack = store.next_pack;
    store.next_pack += static_cast<u32>(writers);
    FrameWriter writer{writers, [&](size_t worker) {
                           return store.PackPath(first_pack + static_cast<u32>(worker));
                       }};
    const u32 first_new_frame = store.frame_limit;
    std::atomic<u32> next_frame{first_new_frame};
    struct NewFrame {
        u32 frame;
        u16 pages;
        FrameKind kind;
        u32 size;
    };
    struct Worker {
        std::unique_ptr<ZSTD_CCtx, CompressFree> context{ZSTD_createCCtx()};
        std::vector<u8> staging = std::vector<u8>(BlockSize);
        std::vector<u8> packed = std::vector<u8>(ZSTD_COMPRESSBOUND(BlockSize));
        std::vector<NewFrame> frames;
        u64 zero{}, fresh{}, shared{}, shared_in_save{};
        u64 from_snapshot{};
        PassTimes times;
    };
    std::vector<Worker> work((std::max<size_t>)(workers, 1));
    const SpreadOrder order{pieces.size()};
    stats.available_start_bytes = GetAvailablePhysicalMemory().value_or(0);
    ZeroPageRelease release;
    const auto pass_start = Clock::now();
    if (progress) {
        progress->Pieces(pieces.size());
    }
    ParallelFor(
        pieces.size(),
        [&](size_t step, size_t worker_index) {
            if (progress) {
                progress->PieceDone();
            }
            if (writer.Failed()) {
                return;
            }
            const Piece& piece = pieces[order[step]];
            Worker& worker = work[worker_index];
            const u64 page_total = piece.size / PageSize;
            u32 frame = NoFrame;
            u8 fresh_in_block = 0;
            u64 zero_pages = 0;
            release.Step(step);
            // The bytes of the block: the snapshot's copy when it has one.
            const u8* block = base + piece.offset;
            if (const u8* const copy = snapshot != nullptr ? snapshot->Find(piece.offset) : nullptr) {
                block = copy;
                ++worker.from_snapshot;
            }
            for (u64 k = 0; k < page_total; ++k) {
                const u8* const page = block + k * PageSize;
                const u64 number = piece.first_page + k;
                const auto begun = Clock::now();
                const bool zero = IsZero(page, PageSize);
                const auto checked = Clock::now();
                worker.times.zero += checked - begun;
                if (zero) {
                    ++worker.zero;
                    zero_pages |= u64{1} << k;
                } else {
                    const PageHash hash = HashPage(page);
                    const auto found = store.index.FindOrInsert(hash, [&] {
                        if (frame == NoFrame) {
                            frame = next_frame.fetch_add(1);
                        }
                        return PageRef{frame, fresh_in_block};
                    });
                    table.kinds[number] = StoredPage;
                    hashes[number] = hash;
                    if (found) {
                        refs[number] = *found;
                        ++worker.shared;
                        worker.shared_in_save += found->frame >= first_new_frame ? 1 : 0;
                    } else {
                        refs[number] = {frame, fresh_in_block};
                        std::memcpy(worker.staging.data() + fresh_in_block * PageSize, page,
                                    PageSize);
                        ++fresh_in_block;
                        ++worker.fresh;
                    }
                    worker.times.hash += Clock::now() - checked;
                }
            }
            // A block that came from the snapshot's copy was not read in guest memory.
            if (block == base + piece.offset) {
                release.Release(block, zero_pages);
            }
            if (fresh_in_block == 0) {
                return;
            }
            // The new pages of the block are one frame: packed when that makes them smaller.
            const auto packing = Clock::now();
            const u64 raw_size = u64{fresh_in_block} * PageSize;
            const u8* data = worker.staging.data();
            u64 data_size = raw_size;
            FrameKind kind = FrameKind::Raw;
            if (worker.context) {
                const size_t size = ZSTD_compressCCtx(worker.context.get(), worker.packed.data(),
                                                      worker.packed.size(), data, raw_size, 1);
                if (!ZSTD_isError(size) && size < raw_size) {
                    data = worker.packed.data();
                    data_size = size;
                    kind = FrameKind::Zstd;
                }
            }
            const FrameHeader header{.magic = FrameMagic,
                                     .frame = frame,
                                     .pages = fresh_in_block,
                                     .kind = static_cast<u8>(kind),
                                     .reserved = 0,
                                     .data_size = static_cast<u32>(data_size)};
            const u64 size = sizeof(header) + data_size;
            worker.times.zstd += Clock::now() - packing;
            u8* const room = writer.Room(worker_index, size);
            const auto copying = Clock::now();
            std::memcpy(room, &header, sizeof(header));
            std::memcpy(room + sizeof(header), data, data_size);
            writer.Add(worker_index, frame, size);
            worker.frames.push_back({frame, fresh_in_block, kind, static_cast<u32>(size)});
            worker.times.zstd += Clock::now() - copying;
        },
        [&](size_t worker_index) { writer.Finish(worker_index); });
    stats.times.pass_ms = MsSince(pass_start);
    const bool closed = writer.Close();
    state.packs = writer.Paths();
    writer.ReleaseFiles();
    stats.times.threads = static_cast<u32>(workers);
    stats.times.file_writes = writer.Writes();
    stats.times.unbuffered = writer.Unbuffered();
    if (!closed) {
        error = fmt::format("{} (in {})", writer.Failure(), store.folder.generic_string());
        return false;
    }

    // The new frames get their places, and the table its columns.
    const u32 frame_end = next_frame.load();
    store.frame_limit = frame_end;
    for (size_t index = 0; index < work.size(); ++index) {
        const Worker& worker = work[index];
        std::unordered_map<u32, u64> place;
        for (const auto& [frame, offset] : writer.Placed(index)) {
            place.emplace(frame, offset);
        }
        for (const NewFrame& made : worker.frames) {
            const auto it = place.find(made.frame);
            if (it == place.end()) {
                error = "a frame of the save has no place in the store";
                return false;
            }
            store.frames[made.frame] = {.offset = it->second,
                                        .pack = first_pack + static_cast<u32>(index),
                                        .size = made.size,
                                        .pages = made.pages,
                                        .kind = made.kind};
        }
        stats.zero_pages += worker.zero;
        stats.new_pages += worker.fresh;
        stats.snapshot_blocks += worker.from_snapshot;
        stats.shared_pages += worker.shared;
        stats.shared_in_save_pages += worker.shared_in_save;
        stats.times.work_hash_ms += Ms(worker.times.hash);
        stats.times.work_zero_ms += Ms(worker.times.zero);
        stats.times.work_zstd_ms += Ms(worker.times.zstd);
    }
    for (u32 frame = first_new_frame; frame < frame_end; ++frame) {
        if (!store.frames.contains(frame)) {
            error = "a frame of the save was not written";
            return false;
        }
    }
    for (u64 page = 0; page < page_count; ++page) {
        if (table.kinds[page] == StoredPage) {
            table.hashes.push_back(hashes[page]);
            table.frames.push_back(refs[page].frame);
            table.indexes.push_back(refs[page].index);
        }
    }
    stats.added_bytes = writer.Bytes();
    stats.pages = page_count;
    stats.blocks = pieces.size();
    for (const MemoryRange& range : ranges) {
        stats.raw_bytes += range.size;
    }
    stats.times.work_file_ms = writer.time.Ms();
    stats.times.page_faults = GetProcessPageFaults() - faults_before;
    stats.ms = MsSince(start);
    state.written = true;
    return true;
}

bool CommitMemoryImage(PendingImage& pending, const std::filesystem::path& table_path,
                       MemoryImageStats& stats, std::string& error) {
    const auto start = Clock::now();
    auto& state = ImageAccess::Of(pending);
    if (!state.written || state.committed || !state.guard.Locked()) {
        error = "no written image to commit";
        return false;
    }
    MemoryStore& store = *state.store;
    // A cleanup keeps the pages of the slot tables that it finds, so a table goes only where
    // it looks.
    std::error_code ec;
    const std::filesystem::path relative =
        std::filesystem::weakly_canonical(table_path, ec).lexically_relative(store.root);
    const auto depth = std::distance(relative.begin(), relative.end());
    if (table_path.filename() != TableName || relative.empty() || *relative.begin() == ".." ||
        depth < 2 || depth > 3) {
        error = fmt::format("a slot table is a {} one or two folders below {}", TableName,
                            store.root.generic_string());
        return false;
    }
    // The new pages are safe on the disk before the frame table names them, and the frame
    // table before a slot table uses it. Until the slot table's rename, every table that
    // exists is whole.
    for (const auto& path : state.packs) {
        if (!SyncFile(path)) {
            error = fmt::format("cannot flush {}", path.generic_string());
            return false;
        }
    }
    const Written frames_written = store.SaveFrames(&state.table);
    // A frame table that is in place names the new pack, also when it is not safe on the disk.
    state.frames_published = state.frames_published || frames_written != Written::No;
    if (frames_written != Written::Durable) {
        error = fmt::format("cannot write the frame table of {}", store.folder.generic_string());
        return false;
    }
    const std::vector<u8> table_bytes = EncodeTable(state.table);
    if (table_bytes.empty() || WriteDurably(table_path, table_bytes) != Written::Durable) {
        error = fmt::format("cannot write {}", table_path.generic_string());
        return false;
    }
    state.table = {};
    stats.table_bytes = table_bytes.size();
    stats.store_bytes = store.Bytes();
    stats.index_pages = store.index.Pages();
    stats.index_bytes = store.index.Bytes();
    state.committed = true;
    stats.times.commit_ms = MsSince(start);
    return true;
}

std::optional<std::vector<MemoryRange>> ReadMemoryImageRanges(const std::filesystem::path& table,
                                                              u64 memory_size,
                                                              std::string& error) {
    MemoryStoreLock lock{table};
    const auto ranges = lock.ReadRanges(memory_size, error);
    if (!ranges) {
        return std::nullopt;
    }
    return std::vector<MemoryRange>{ranges->begin(), ranges->end()};
}

std::optional<std::span<const MemoryRange>> MemoryStoreLock::ReadRanges(u64 memory_size,
                                                                        std::string& error) {
    if (!Usable()) {
        error = fmt::format("cannot find or lock the store of {}", state->path.generic_string());
        return std::nullopt;
    }
    MemoryStore& store = *state->store;
    if (state->table) {
        if (memory_size != state->memory_size || !store.opened || store.revision != state->revision) {
            error = "the memory size or store changed during the load";
            return std::nullopt;
        }
    } else {
        if (!store.Open(error)) {
            return std::nullopt;
        }
        state->table = ReadTable(store, state->path, memory_size, error);
        if (!state->table) {
            return std::nullopt;
        }
        state->memory_size = memory_size;
        state->revision = store.revision;
    }
    return state->table->ranges;
}

bool MemoryStoreLock::Restore(u8* base, u64 memory_size, MemoryImageStats& stats,
                              std::string& error, std::vector<MemoryRange>* restored,
                              Progress* progress, MemoryRange keep) {
    const auto start = Clock::now();
    const u64 faults_before = GetProcessPageFaults();
    stats = {};
    if (keep.offset % PageSize || keep.size % PageSize || keep.offset > memory_size ||
        keep.size > memory_size - keep.offset) {
        error = "the range to keep is not whole pages of guest memory";
        return false;
    }
    if (!ReadRanges(memory_size, error)) {
        return false;
    }
    MemoryStore& store = *state->store;
    const auto& table = state->table;
    const std::vector<Piece> pieces = PiecesOf(table->ranges, keep);
    // The place of each stored page in the table's columns.
    std::vector<u32> column(table->kinds.size());
    {
        u32 next = 0;
        for (size_t page = 0; page < table->kinds.size(); ++page) {
            column[page] = next;
            next += table->kinds[page] == StoredPage ? 1 : 0;
        }
    }

    // One pass: each host thread compares the pages of a block with the table (a zero page by
    // a check for zeros, the others by their hash), and for each page that differs reads its
    // frame from the store with its own file handles, unpacks it, checks the page against its
    // hash and writes it. After a page that cannot be read or is damaged, the threads start no
    // other block.
    struct Worker {
        /// The last few pack files that the worker read, open. A save has a file for each of its
        /// threads, so all of them open at once could pass the limit of open files (512 streams
        /// of the C runtime on Windows).
        std::vector<std::pair<u32, std::ifstream>> packs;
        std::unique_ptr<ZSTD_DCtx, DecompressFree> context{ZSTD_createDCtx()};
        std::vector<u8> stored;
        std::vector<u8> decoded = std::vector<u8>(BlockSize);
        u32 decoded_frame{NoFrame};
        u32 failed_frame{NoFrame};
        bool read_error{};
        std::vector<MemoryRange> changed;
        u64 fetched{};
        u64 restored_blocks{}, zeroed{}, frames_read{}, read_bytes{};
        PassTimes times;
    };
    constexpr size_t NoBlock = ~size_t{0};
    std::vector<Worker> workers(WorkerCount());
    std::atomic<size_t> damaged{NoBlock};
    std::atomic<bool> unread{false};
    const SpreadOrder order{pieces.size()};
    stats.available_start_bytes = GetAvailablePhysicalMemory().value_or(0);
    ZeroPageRelease release;
    const auto mark_damaged = [&](Worker& worker, size_t block, u32 frame) {
        worker.failed_frame = frame;
        size_t lowest = damaged.load();
        while (block < lowest && !damaged.compare_exchange_weak(lowest, block)) {
        }
    };
    // Reads the frame into worker.decoded. False when it cannot be read or is damaged.
    const auto load_frame = [&](Worker& worker, u32 frame_id) {
        if (worker.decoded_frame == frame_id) {
            return true;
        }
        worker.decoded_frame = NoFrame;
        const Frame& frame = std::as_const(store.frames).at(frame_id);
        const auto reading = Clock::now();
        constexpr size_t OpenPacks = 4;
        auto it = std::ranges::find(worker.packs, frame.pack, &std::pair<u32, std::ifstream>::first);
        if (it == worker.packs.end()) {
            if (worker.packs.size() == OpenPacks) {
                worker.packs.erase(worker.packs.begin());
            }
            worker.packs.emplace_back(frame.pack, std::ifstream{store.PackPath(frame.pack),
                                                                std::ios::binary});
            it = worker.packs.end() - 1;
        }
        std::ifstream& file = it->second;
        worker.stored.resize(frame.size);
        file.seekg(static_cast<std::streamoff>(frame.offset));
        file.read(reinterpret_cast<char*>(worker.stored.data()), frame.size);
        const auto read = Clock::now();
        worker.times.file += read - reading;
        if (!file) {
            file.clear();
            worker.failed_frame = frame_id;
            worker.read_error = true;
            unread.store(true);
            return false;
        }
        ++worker.frames_read;
        worker.read_bytes += frame.size;
        if (frame.kind == FrameKind::Zstd && !worker.context) {
            unread.store(true);
            return false;
        }
        const bool valid = DecodeFrame(frame_id, frame, worker.stored.data(), worker.decoded.data(),
                                       worker.context.get());
        worker.times.zstd += Clock::now() - read;
        if (valid) {
            worker.decoded_frame = frame_id;
        } else {
            worker.failed_frame = frame_id;
        }
        return valid;
    };
    const auto pass_start = Clock::now();
    if (progress) {
        progress->Pieces(pieces.size());
    }
    ParallelFor(pieces.size(), [&](size_t step, size_t worker_index) {
        if (progress) {
            progress->PieceDone();
        }
        if (unread.load() || damaged.load() != NoBlock) {
            return;
        }
        const size_t block = order[step];
        const Piece& piece = pieces[block];
        Worker& worker = workers[worker_index];
        // Bit k: page k of the block was written.
        u64 written = 0;
        // Bit k: page k of the block was zero before the pass and stays zero.
        u64 zero_pages = 0;
        release.Step(step);
        // The stored pages that differ: their place in the table's columns and in the block.
        std::array<std::pair<u32, u8>, BlockPages> fetch{};
        size_t fetch_count = 0;
        const u64 page_total = piece.size / PageSize;
        for (u64 k = 0; k < page_total; ++k) {
            const u64 number = piece.first_page + k;
            u8* const memory = base + piece.offset + k * PageSize;
            const u64 bit = u64{1} << k;
            const auto begun = Clock::now();
            if (table->kinds[number] == ZeroPage) {
                const bool zero = IsZero(memory, PageSize);
                worker.times.zero += Clock::now() - begun;
                if (zero) {
                    zero_pages |= bit;
                } else {
                    std::memset(memory, 0, PageSize);
                    ++worker.zeroed;
                    written |= bit;
                }
                continue;
            }
            const u32 at = column[number];
            const PageHash have = HashPage(memory);
            worker.times.hash += Clock::now() - begun;
            if (have != table->hashes[at]) {
                fetch[fetch_count++] = {at, static_cast<u8>(k)};
            }
        }
        release.Release(base + piece.offset, zero_pages);
        // The pages that differ, frame by frame: each frame is read and unpacked once.
        std::sort(fetch.begin(), fetch.begin() + fetch_count, [&](const auto& a, const auto& b) {
            return table->frames[a.first] < table->frames[b.first];
        });
        for (size_t i = 0; i < fetch_count; ++i) {
            const auto [at, k] = fetch[i];
            if (!load_frame(worker, table->frames[at])) {
                if (worker.failed_frame != NoFrame && !worker.read_error) {
                    mark_damaged(worker, block, worker.failed_frame);
                }
                return;
            }
            const u8* const source = worker.decoded.data() + table->indexes[at] * PageSize;
            const auto checking = Clock::now();
            if (HashPage(source) != table->hashes[at]) {
                mark_damaged(worker, block, table->frames[at]);
                return;
            }
            std::memcpy(base + piece.offset + u64{k} * PageSize, source, PageSize);
            worker.times.copy += Clock::now() - checking;
            ++worker.fetched;
            written |= u64{1} << k;
        }
        // The written pages as pieces, in the order of the memory.
        for (u64 k = 0; k < BlockPages; ++k) {
            if (((written >> k) & 1) == 0) {
                continue;
            }
            const u64 offset = piece.offset + k * PageSize;
            if (k != 0 && ((written >> (k - 1)) & 1) != 0) {
                worker.changed.back().size += PageSize;
            } else {
                worker.changed.push_back({offset, PageSize});
            }
        }
        worker.restored_blocks += written != 0 ? 1 : 0;
    });
    stats.times.pass_ms = MsSince(pass_start);
    stats.times.threads = static_cast<u32>((std::min)(WorkerCount(), pieces.size()));
    if (damaged.load() != NoBlock || unread.load()) {
        // A later load can retry a disk error. A save must use a fresh copy of those pages.
        store.index_ready = false;
        for (const Worker& worker : workers) {
            if (worker.failed_frame != NoFrame) {
                store.MarkFailed(worker.failed_frame, !worker.read_error);
            }
        }
    }
    if (unread.load()) {
        error = fmt::format("cannot read the store {}", store.folder.generic_string());
        return false;
    }
    if (damaged.load() != NoBlock) {
        error = fmt::format("block {} of {} is damaged in the store", damaged.load(),
                            state->path.generic_string());
        return false;
    }

    const size_t restored_before = restored != nullptr ? restored->size() : 0;
    for (const Worker& worker : workers) {
        stats.restored_blocks += worker.restored_blocks;
        stats.fetched_pages += worker.fetched;
        stats.zeroed_pages += worker.zeroed;
        stats.frames_read += worker.frames_read;
        stats.read_bytes += worker.read_bytes;
        stats.times.work_hash_ms += Ms(worker.times.hash);
        stats.times.work_zero_ms += Ms(worker.times.zero);
        stats.times.work_zstd_ms += Ms(worker.times.zstd);
        stats.times.work_file_ms += Ms(worker.times.file);
        stats.times.work_copy_ms += Ms(worker.times.copy);
        if (restored != nullptr) {
            restored->insert(restored->end(), worker.changed.begin(), worker.changed.end());
        }
    }
    if (restored != nullptr) {
        // In the order of the memory, whatever thread wrote a block.
        std::sort(restored->begin() + static_cast<std::ptrdiff_t>(restored_before), restored->end(),
                  [](const MemoryRange& a, const MemoryRange& b) { return a.offset < b.offset; });
    }
    stats.blocks = pieces.size();
    stats.pages = table->kinds.size();
    stats.zero_pages = table->kinds.size() - table->hashes.size();
    for (const MemoryRange& range : table->ranges) {
        stats.raw_bytes += range.size;
    }
    stats.times.page_faults = GetProcessPageFaults() - faults_before;
    stats.ms = MsSince(start);
    return true;
}

void MemoryStore::Prepare(std::stop_token stop) {
    const StoreGuard guard{*this, true, StoreGuard::Wait::UntilStop, stop};
    std::string error;
    if (guard.Locked() && Open(error)) {
        static_cast<void>(BuildIndex());
    }
}

bool MemoryStore::CleanUp(std::stop_token stop) {
    // The cleanup holds the lock to its end, so no save or restore of any process runs in it.
    // It stops at once when a save or a restore of this process waits: the next one goes on.
    const auto wait = stop.stop_possible() ? StoreGuard::Wait::UntilStop : StoreGuard::Wait::Bounded;
    StoreGuard guard{*this, true, wait, stop};
    std::string error;
    if (!guard.Locked() || !Open(error)) {
        return false;
    }
    const int exceptions = std::uncaught_exceptions();
    const auto discard = ::detail::MakeScopeGuard([&] {
        if (std::uncaught_exceptions() > exceptions) {
            // Removal and compaction can change the index before the frame table is published.
            Forget();
        }
    });
    const auto give_way = [&] {
        if (stop.stop_requested()) {
            return true;
        }
        if (waiting.load() == 0) {
            return false;
        }
        if (stop.stop_possible()) {
            CleanUpLater();
        }
        return true;
    };
    // Which frames the slot tables use.
    std::vector<std::filesystem::path> tables;
    std::vector<std::filesystem::path> folders{root};
    if (!FindTables(tables, &folders)) {
        return false;
    }
    // Every folder that the scan looked in is safe on the disk as the scan sees it, also one
    // that a table left: a power loss cannot give back a slot table (renamed or deleted
    // before) whose frames go. No save renames slot folders while the cleanup holds the lock.
    for (const auto& slot_folder : folders) {
        if (give_way() || !SyncFolderNames(slot_folder)) {
            return false;
        }
    }
    for (auto& [frame_id, frame] : frames) {
        frame.live = false;
    }
    for (const auto& path : tables) {
        if (give_way()) {
            return false;
        }
        const TableFile file = ReadTableFile(path);
        const auto table =
            file.kind == TableFile::Kind::Table ? DecodeTable(file.bytes) : std::nullopt;
        if (!table) {
            // A table that cannot be read could use any frame.
            return false;
        }
        if (table->store != id) {
            continue;
        }
        // A missing pack does not change which frames the table uses.
        for (size_t i = 0; i < table->frames.size(); ++i) {
            const auto it = frames.find(table->frames[i]);
            if (it == frames.end() || table->indexes[i] >= it->second.pages) {
                return false;
            }
            it->second.live = true;
        }
    }
    if (give_way()) {
        return false;
    }
    if (boost::unordered::erase_if(frames, [](const auto& item) { return !item.second.live; })) {
        index.RemoveIf([&](u32 frame) { return !frames.contains(frame); });
        std::erase_if(bad_frames, [&](const auto& entry) { return !frames.contains(entry.first); });
    }
    // The frame table on the disk is the one in RAM, safe on the disk, before any file goes:
    // a file that it does not name is then of no frame table that a power loss gives back.
    // The slot folders that the scan saw are safe on the disk since their save settled.
    if (SaveFrames() != Written::Durable) {
        Forget();
        return false;
    }
    // The files that no frame uses go. The used frames of a file that is more than half unused
    // go to a new file.
    std::map<u32, u64> used_bytes;
    std::unordered_set<u32> damaged_packs;
    for (const auto& [number, frame] : frames) {
        used_bytes[frame.pack] += frame.size;
        if (frame.skip_reuse) {
            damaged_packs.insert(frame.pack);
        }
    }
    std::vector<u32> compact;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator{folder, ec}) {
        const std::string name = entry.path().filename().string();
        unsigned pack = 0;
        if (std::sscanf(name.c_str(), "pack-%u.bin", &pack) != 1 || name != PackName(pack)) {
            continue;
        }
        const auto used = used_bytes.find(static_cast<u32>(pack));
        const u64 size = entry.file_size(ec);
        if (used == used_bytes.end()) {
            std::filesystem::remove(entry.path(), ec);
        } else if (!ec && used->second * 2 < size) {
            // More than half of the file is unused, and the new file is smaller by more than
            // its padding: a file of a few small frames is not written again and again.
            const u64 rewritten = used->second + (used->second / ChunkSize + 1) * FileAlign;
            if (size > rewritten + 64 * 1024) {
                compact.push_back(static_cast<u32>(pack));
            }
        }
    }
    for (const u32 pack : compact) {
        if (give_way() || next_pack == ~u32{0}) {
            return false;
        }
        if (damaged_packs.contains(pack) || !CheckPack(pack) || packs.at(pack).verified) {
            continue;
        }
        const u32 target = next_pack++;
        FrameWriter writer{1, [&](size_t) { return PackPath(target); }};
        std::ifstream source{PackPath(pack), std::ios::binary};
        bool ok = static_cast<bool>(source);
        std::vector<u8> bytes;
        for (const auto& [frame, info] : frames) {
            if (!ok) {
                break;
            }
            if (info.pack != pack) {
                continue;
            }
            if (give_way()) {
                ok = false;
                break;
            }
            bytes.resize(info.size);
            source.seekg(static_cast<std::streamoff>(info.offset));
            source.read(reinterpret_cast<char*>(bytes.data()), info.size);
            ok = static_cast<bool>(source);
            if (ok) {
                std::memcpy(writer.Room(0, bytes.size()), bytes.data(), bytes.size());
                writer.Add(0, frame, bytes.size());
            }
        }
        writer.Finish(0);
        // Windows does not delete a file that a stream has open.
        source.close();
        ok = writer.Close() && ok && SyncFile(PackPath(target));
        if (!ok) {
            return false;
        }
        for (const auto& [frame, offset] : writer.Placed(0)) {
            frames[frame].pack = target;
            frames[frame].offset = offset;
        }
        const Written written = SaveFrames(nullptr, target);
        if (written != Written::No) {
            writer.ReleaseFiles();
        }
        if (written != Written::Durable) {
            // Not written: the frame table on the disk names the old file, and the new one
            // goes. Not safe on the disk: either can be the one it names, and both stay.
            Forget();
            return false;
        }
        std::filesystem::remove(PackPath(pack), ec);
    }
    return true;
}

void PrepareMemoryStoreLater(const std::filesystem::path& store_root) {
    // A restart of the same title keeps its index. Other stores finish pending work first.
    const auto key = StoreKey(store_root).generic_string();
    auto& registry = Registry();
    std::vector<std::shared_ptr<MemoryStore>> idle;
    {
        std::scoped_lock lock{registry.mutex};
        for (auto it = registry.stores.begin(); it != registry.stores.end();) {
            auto& store = it->second;
            if (it->first == key) {
                store->retiring = false;
            } else if (store.use_count() == 1 && !store->ReleaseOnWorker()) {
                idle.push_back(std::move(store));
                it = registry.stores.erase(it);
                continue;
            }
            ++it;
        }
    }
    std::error_code ec;
    if (std::filesystem::is_regular_file(store_root / StoreFolder / "store.id", ec)) {
        StoreAt(store_root)->PrepareLater();
    }
}

void CleanUpMemoryStoreLater(const std::filesystem::path& store_root) {
    std::error_code ec;
    if (std::filesystem::is_directory(store_root / StoreFolder, ec)) {
        StoreAt(store_root)->CleanUpLater();
    }
}

bool CleanUpMemoryStoreNow(const std::filesystem::path& store_root) {
    return StoreAt(store_root)->CleanUp(std::stop_token{});
}

bool HasMemoryStoreForTests(const std::filesystem::path& store_root) {
    const auto key = StoreKey(store_root).generic_string();
    auto& registry = Registry();
    std::scoped_lock lock{registry.mutex};
    return registry.stores.contains(key);
}

void ForgetMemoryStores() {
    Registry().Clear();
}

void SetPackWriteFailuresForTests(std::function<u32()> fail) {
    std::scoped_lock lock{write_failures_mutex};
    write_failures = std::move(fail);
}

BlockSnapshot::BlockSnapshot(const u8* base, std::span<const MemoryRange> ranges,
                             std::span<const MemoryRange> unstable) {
    std::vector<Piece> pieces = PiecesOf(ranges);
    std::erase_if(pieces, [&unstable](const Piece& piece) {
        return std::ranges::none_of(unstable, [&piece](const MemoryRange& range) {
            return piece.offset < range.offset + range.size &&
                   range.offset < piece.offset + piece.size;
        });
    });
    // Find() looks the offsets up in order, also for ranges that do not come in order.
    std::ranges::sort(pieces, {}, &Piece::offset);
    offsets.reserve(pieces.size());
    bytes.resize(pieces.size() * BlockSize);
    for (size_t i = 0; i < pieces.size(); ++i) {
        offsets.push_back(pieces[i].offset);
        std::memcpy(bytes.data() + i * BlockSize, base + pieces[i].offset, pieces[i].size);
    }
}

const u8* BlockSnapshot::Find(u64 offset) const {
    const auto it = std::ranges::lower_bound(offsets, offset);
    if (it == offsets.end() || *it != offset) {
        return nullptr;
    }
    return bytes.data() + static_cast<size_t>(it - offsets.begin()) * BlockSize;
}

void RunWithMemoryPass(const std::function<void()>& pass, const std::function<void()>& here) {
    std::exception_ptr pass_error;
    const auto run = [&] {
        try {
            pass();
        } catch (...) {
            pass_error = std::current_exception();
        }
    };
    {
        std::jthread thread;
        if (!TryStart(thread, run)) {
            run();
        }
        here();
    }
    if (pass_error) {
        std::rethrow_exception(pass_error);
    }
}

#include "common/savestate/memory_image_first.inc"

} // namespace Common::SaveState
