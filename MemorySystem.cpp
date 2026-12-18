// ============================================================
// MemorySystem.cpp
// A low-level, unified memory management system.
//
// This file combines several allocators and data structures
// into a single coherent system:
//
//   1. Arena          -- a raw contiguous memory region
//   2. BlockHeader    -- metadata for each memory block
//   3. FreeList       -- first-fit allocator with coalescing
//   4. SlabAllocator  -- multiple size classes for small objects
//   5. ObjectPool     -- typed pools with automatic return
//   6. RingBuffer     -- circular buffer for logs/events
//   7. MemorySystem   -- facade that ties everything together
//
// The system is designed for low-level control:
//   - Manual alignment
//   - Explicit destructor calls
//   - Raw byte manipulation
//   - Custom metadata headers
//
// Note: this file contains no main() and can be included or
// linked into another project.
// ============================================================

#include <iostream>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <array>
#include <vector>
#include <optional>
#include <type_traits>
#include <variant>
#include <string>
#include <algorithm>
#include <chrono>
#include <sstream>
#include <cassert>

// ============================================================
// SECTION 1: LOW-LEVEL UTILITIES
// ============================================================

namespace memsys {

// ------------------------------------------------------------
// Align a size up to the given alignment.
// Alignment must be a power of two.
// ------------------------------------------------------------
inline constexpr std::size_t align_up(std::size_t size, std::size_t alignment) noexcept {
    return (size + alignment - 1) & ~(alignment - 1);
}

// ------------------------------------------------------------
// Align a pointer up to the given alignment.
// ------------------------------------------------------------
inline void* align_ptr(void* ptr, std::size_t alignment) noexcept {
    std::uintptr_t address = reinterpret_cast<std::uintptr_t>(ptr);
    std::uintptr_t aligned = (address + alignment - 1) & ~(alignment - 1);
    return reinterpret_cast<void*>(aligned);
}

// ------------------------------------------------------------
// Default alignment used throughout the system.
// ------------------------------------------------------------
constexpr std::size_t DEFAULT_ALIGNMENT = alignof(std::max_align_t);

// ------------------------------------------------------------
// Arena: a raw contiguous memory region.
// Owns a single block of bytes; provides bump allocation.
// ------------------------------------------------------------
class Arena {
private:
    unsigned char* m_data = nullptr;
    std::size_t m_size = 0;
    std::size_t m_offset = 0;  // Current bump offset.

public:
    explicit Arena(std::size_t size) {
        m_size = size;
        // Allocate raw memory aligned to max_align_t.
        // Use nothrow to return nullptr instead of throwing.
        m_data = static_cast<unsigned char*>(
            ::operator new(size, std::align_val_t(DEFAULT_ALIGNMENT), std::nothrow)
        );
        if (m_data == nullptr) {
            m_size = 0;
            return;
        }
        std::memset(m_data, 0, size);
    }

    ~Arena() {
        if (m_data != nullptr) {
            ::operator delete(m_data, std::align_val_t(DEFAULT_ALIGNMENT));
        }
    }

    Arena(const Arena&) = delete;
    Arena& operator=(const Arena&) = delete;

    // Bump-allocate `size` bytes with the given alignment.
    // Returns nullptr if the arena is exhausted or alignment is invalid.
    void* allocate(std::size_t size, std::size_t alignment = DEFAULT_ALIGNMENT) {
        if (m_data == nullptr || m_size == 0) return nullptr;
        if (alignment == 0 || (alignment & (alignment - 1)) != 0) return nullptr;

        std::size_t aligned_offset = align_up(m_offset, alignment);
        if (aligned_offset > m_size || size > m_size - aligned_offset) {
            return nullptr; // out of memory or overflow
        }

        void* ptr = m_data + aligned_offset;
        m_offset = aligned_offset + size;
        return ptr;
    }

    // Reset the bump pointer (does not free memory).
    void reset() {
        m_offset = 0;
    }

    std::size_t size() const { return m_size; }
    // Returns total allocated bytes including fragmentation overhead.
    std::size_t used() const { return m_offset; }
    std::size_t remaining() const { return m_size - m_offset; }
    unsigned char* data() { return m_data; }
    const unsigned char* data() const { return m_data; }
};

// ============================================================
// SECTION 2: BLOCK HEADER AND FREE LIST
// ============================================================

// ------------------------------------------------------------
// BlockHeader: metadata stored at the beginning of each block.
// Used by the FreeList allocator.
// ------------------------------------------------------------
struct alignas(DEFAULT_ALIGNMENT) BlockHeader {
    std::size_t size;        // Size of the data area (excluding header).
    bool isFree;             // True if the block is free.
    BlockHeader* next;       // Next block in the free list.
    BlockHeader* prev;       // Previous block (for coalescing).
};

static_assert(alignof(BlockHeader) <= DEFAULT_ALIGNMENT,
              "BlockHeader alignment must not exceed arena alignment");

static_assert(sizeof(BlockHeader) % alignof(BlockHeader) == 0,
              "BlockHeader size must be a multiple of its alignment");

// ------------------------------------------------------------
// FreeList: first-fit allocator with coalescing.
// Manages a single contiguous region of memory.
// ------------------------------------------------------------
class FreeList {
private:
    Arena& m_arena;              // Reference to the arena that owns memory.
    BlockHeader* m_head = nullptr; // Head of the block list.
    std::size_t m_allocated = 0;
    std::size_t m_peak = 0;

    // Align a size to BlockHeader alignment.
    static std::size_t align_block(std::size_t size) noexcept {
        return align_up(size, alignof(BlockHeader));
    }

    // Find the first free block that fits.
    BlockHeader* find_fit(std::size_t size) {
        BlockHeader* current = m_head;
        while (current != nullptr) {
            if (current->isFree && current->size >= size) {
                return current;
            }
            current = current->next;
        }
        return nullptr;
    }

    // Split a block if there is enough room for a new header.
    void split(BlockHeader* block, std::size_t size) {
        const std::size_t min_split = sizeof(BlockHeader) + alignof(BlockHeader);
        if (size > block->size || block->size - size < min_split) return;

        // Create a new header after the allocated part.
        unsigned char* raw = reinterpret_cast<unsigned char*>(block);
        BlockHeader* new_block = reinterpret_cast<BlockHeader*>(
            raw + sizeof(BlockHeader) + size
        );

        new_block->size = block->size - size - sizeof(BlockHeader);
        new_block->isFree = true;
        new_block->next = block->next;
        new_block->prev = block;

        if (block->next != nullptr) block->next->prev = new_block;
        block->next = new_block;
        block->size = size;
    }

    // Coalesce a free block with its neighbors.
    void coalesce(BlockHeader* block) {
        // Merge with next.
        if (block->next != nullptr && block->next->isFree) {
            BlockHeader* next = block->next;
            block->size += sizeof(BlockHeader) + next->size;
            block->next = next->next;
            if (next->next != nullptr) next->next->prev = block;
        }

        // Merge with previous.
        if (block->prev != nullptr && block->prev->isFree) {
            BlockHeader* prev = block->prev;
            prev->size += sizeof(BlockHeader) + block->size;
            prev->next = block->next;
            if (block->next != nullptr) block->next->prev = prev;
        }
    }

    // Basic sanity: pointer is inside this arena and points to data.
    bool owns(const void* ptr) const {
        if (m_arena.data() == nullptr || ptr == nullptr) return false;
        const unsigned char* p = static_cast<const unsigned char*>(ptr);
        return p >= m_arena.data() && p < m_arena.data() + m_arena.size();
    }

public:
    explicit FreeList(Arena& arena) : m_arena(arena) {
        // Carve the whole remaining arena into a single free block.
        const std::size_t available = m_arena.remaining();
        if (available < sizeof(BlockHeader) + alignof(BlockHeader)) return;

        void* raw = m_arena.allocate(available);
        if (raw == nullptr) return;

        m_head = reinterpret_cast<BlockHeader*>(raw);
        m_head->size = available - sizeof(BlockHeader);
        m_head->isFree = true;
        m_head->next = nullptr;
        m_head->prev = nullptr;
    }

    bool valid() const { return m_head != nullptr; }

    // Allocate `size` bytes.
    void* allocate(std::size_t size) {
        if (!valid()) return nullptr;
        size = align_block(size);

        BlockHeader* block = find_fit(size);
        if (block == nullptr) return nullptr;

        split(block, size);
        block->isFree = false;

        m_allocated += block->size;
        if (m_allocated > m_peak) m_peak = m_allocated;

        // Return pointer to the data area (after the header).
        return reinterpret_cast<unsigned char*>(block) + sizeof(BlockHeader);
    }

    // deallocate: ptr must be a pointer previously returned by allocate().
    // Passing an interior pointer or an unrelated pointer is undefined behavior.
    // Free a pointer previously returned by allocate().
    void deallocate(void* ptr) {
        if (ptr == nullptr || !owns(ptr)) return;

        BlockHeader* block = reinterpret_cast<BlockHeader*>(
            reinterpret_cast<unsigned char*>(ptr) - sizeof(BlockHeader)
        );

        // Guard against double free / invalid pointer.
        if (block->isFree) return;

        block->isFree = true;
        assert(m_allocated >= block->size);
        m_allocated -= block->size;
        coalesce(block);
    }

    std::size_t allocated() const { return m_allocated; }
    std::size_t peak() const { return m_peak; }
};

// ============================================================
// SECTION 3: SLAB ALLOCATOR
// ============================================================

// ------------------------------------------------------------
// SlabAllocator: multiple size classes for small allocations.
// Each slab manages blocks of a fixed size.
// Guarantees alignment up to alignof(void*).
// For types with stricter alignment, use Arena/FreeList or align manually.
// ------------------------------------------------------------
template <std::size_t NumSlabs = 8, std::size_t BlocksPerSlab = 64>
class SlabAllocator {
private:
    struct FreeNode {
        FreeNode* next;
    };

    struct Slab {
        std::size_t blockSize = 0;
        unsigned char* memory = nullptr;
        FreeNode* freeList = nullptr;
        std::size_t freeCount = 0;
        std::size_t totalBlocks = 0;
    };

    Arena& m_arena;
    std::array<Slab, NumSlabs> m_slabs;
    std::size_t m_totalAllocations = 0;
    std::size_t m_totalDeallocations = 0;

    // Find the slab index for a given size.
    std::size_t find_slab(std::size_t size) const {
        std::size_t blockSize = 8;
        for (std::size_t i = 0; i < NumSlabs; ++i) {
            if (size <= blockSize) return i;
            blockSize *= 2;
        }
        return NumSlabs;
    }

    void init_slab(std::size_t index, std::size_t blockSize) {
        Slab& slab = m_slabs[index];
        slab.blockSize = blockSize;
        slab.totalBlocks = BlocksPerSlab;
        slab.freeCount = BlocksPerSlab;

        // Allocate raw memory from the arena.
        slab.memory = static_cast<unsigned char*>(
            m_arena.allocate(blockSize * BlocksPerSlab)
        );

        if (slab.memory == nullptr) {
            slab.totalBlocks = 0;
            slab.freeCount = 0;
            return;
        }

        // Build the free list.
        slab.freeList = reinterpret_cast<FreeNode*>(slab.memory);
        FreeNode* current = slab.freeList;
        for (std::size_t i = 1; i < BlocksPerSlab; ++i) {
            current->next = reinterpret_cast<FreeNode*>(slab.memory + i * blockSize);
            current = current->next;
        }
        current->next = nullptr;
    }

public:
    explicit SlabAllocator(Arena& arena) : m_arena(arena) {
        std::size_t blockSize = 8;
        for (std::size_t i = 0; i < NumSlabs; ++i) {
            init_slab(i, blockSize);
            blockSize *= 2;
        }
    }

    // Allocate `size` bytes.
    void* allocate(std::size_t size) {
        if (size == 0) return nullptr;
        std::size_t slabIndex = find_slab(size);
        if (slabIndex == NumSlabs) return nullptr;

        Slab& slab = m_slabs[slabIndex];
        if (slab.freeList == nullptr) return nullptr;

        FreeNode* node = slab.freeList;
        slab.freeList = node->next;
        --slab.freeCount;
        ++m_totalAllocations;
        return reinterpret_cast<void*>(node);
    }

    // deallocate: ptr must be a pointer previously returned by allocate()
    // with the same size. Passing an unrelated pointer or a wrong size
    // is undefined behavior.
    // Free a pointer allocated by this allocator.
    void deallocate(void* ptr, std::size_t size) {
        if (ptr == nullptr || size == 0) return;

        std::size_t slabIndex = find_slab(size);
        if (slabIndex == NumSlabs) return;

        Slab& slab = m_slabs[slabIndex];
        FreeNode* node = reinterpret_cast<FreeNode*>(ptr);
        node->next = slab.freeList;
        slab.freeList = node;
        ++slab.freeCount;
        ++m_totalDeallocations;
    }

    std::size_t totalAllocations() const { return m_totalAllocations; }
    std::size_t totalDeallocations() const { return m_totalDeallocations; }
};

// ============================================================
// SECTION 4: OBJECT POOL
// ============================================================

// ------------------------------------------------------------
// ObjectPool: typed pool of objects with automatic return.
// Returns std::unique_ptr with a custom deleter.
// ------------------------------------------------------------
template <typename T, std::size_t N>

// ObjectPool contract:
//  - release(ptr) accepts only pointers returned by acquire().
//    An unrelated pointer is a no-op (not UB, but the error is silent).
//  - Ptr returned by acquire() must be destroyed before the pool.
//    Otherwise the deleter calls release() on a destroyed pool (UB).
class ObjectPool {
private:
    struct Block {
        alignas(T) unsigned char storage[sizeof(T)];
        bool allocated = false;

        T* ptr() { return reinterpret_cast<T*>(storage); }
        const T* ptr() const { return reinterpret_cast<const T*>(storage); }
    };

    std::array<Block, N> m_blocks;
    std::vector<std::size_t> m_freeIndices;
    std::size_t m_maxAllocated = 0;

    // Custom deleter that returns the object to the pool.
    struct Deleter {
        ObjectPool* pool;
        void operator()(T* ptr) const {
            if (pool && ptr) pool->release(ptr);
        }
    };

public:
    using Ptr = std::unique_ptr<T, Deleter>;

    ObjectPool() {
        for (std::size_t i = 0; i < N; ++i) {
            m_freeIndices.push_back(N - 1 - i);
        }
    }

    ~ObjectPool() {
        for (auto& block : m_blocks) {
            if (block.allocated) block.ptr()->~T();
        }
    }

    ObjectPool(const ObjectPool&) = delete;
    ObjectPool& operator=(const ObjectPool&) = delete;

    template <typename... Args>
    Ptr acquire(Args&&... args) {
        if (m_freeIndices.empty()) {
            return Ptr(nullptr, Deleter{this});
        }

        std::size_t index = m_freeIndices.back();
        m_freeIndices.pop_back();

        Block& block = m_blocks[index];
        block.allocated = true;

        new (block.ptr()) T(std::forward<Args>(args)...);

        std::size_t used = N - m_freeIndices.size();
        if (used > m_maxAllocated) m_maxAllocated = used;

        return Ptr(block.ptr(), Deleter{this});
    }

    void release(T* ptr) {
        if (ptr == nullptr) return;

        for (std::size_t i = 0; i < N; ++i) {
            Block& block = m_blocks[i];
            if (block.allocated && block.ptr() == ptr) {
                block.ptr()->~T();
                block.allocated = false;
                m_freeIndices.push_back(i);
                return;
            }
        }
    }

    std::size_t size() const { return N; }
    std::size_t available() const { return m_freeIndices.size(); }
    std::size_t inUse() const { return N - m_freeIndices.size(); }
    std::size_t maxUsed() const { return m_maxAllocated; }
};

// ============================================================
// SECTION 5: RING BUFFER
// ============================================================

// ------------------------------------------------------------
// RingBuffer: fixed-size circular buffer.
// Overwrites oldest elements when full.
// ------------------------------------------------------------
template <typename T, std::size_t N>

class RingBuffer {
    static_assert(N > 0, "RingBuffer capacity must be greater than zero");

private:
    std::array<T, N> m_data;
    std::size_t m_head = 0;
    std::size_t m_tail = 0;
    std::size_t m_count = 0;
    std::size_t m_totalPushed = 0;

public:
    RingBuffer() = default;

    void push(const T& value) {
        m_data[m_head] = value;
        m_head = (m_head + 1) % N;

        if (m_count < N) {
            ++m_count;
        } else {
            m_tail = (m_tail + 1) % N;
        }
        ++m_totalPushed;
    }

    std::optional<T> pop() {
        if (m_count == 0) return std::nullopt;
        T value = m_data[m_tail];
        m_tail = (m_tail + 1) % N;
        --m_count;
        return value;
    }

    std::optional<T> peek() const {
        if (m_count == 0) return std::nullopt;
        return m_data[m_tail];
    }

    // clear(): resets head, tail, and count. totalPushed() is not reset.
    void clear() {
        m_head = m_tail = m_count = 0;
    }

    std::size_t size() const { return m_count; }
    static constexpr std::size_t capacity() { return N; }
    bool empty() const { return m_count == 0; }
    bool full() const { return m_count == N; }
    std::size_t totalPushed() const { return m_totalPushed; }

    template <typename Func>
    void forEach(Func&& func) const {
        for (std::size_t i = 0; i < m_count; ++i) {
            std::size_t index = (m_tail + i) % N;
            func(m_data[index]);
        }
    }
};

// ============================================================
// SECTION 6: LOG ENTRY
// ============================================================

// ------------------------------------------------------------
// LogEntry: a single log record stored in the ring buffer.
// ------------------------------------------------------------
enum class LogLevel {
    Info,
    Warning,
    Error
};

struct LogEntry {
    LogLevel level = LogLevel::Info;
    std::string message;
    std::chrono::system_clock::time_point timestamp;

    LogEntry() : timestamp(std::chrono::system_clock::now()) {}

    LogEntry(LogLevel lvl, const std::string& msg)
        : level(lvl)
        , message(msg)
        , timestamp(std::chrono::system_clock::now())
    {}

    std::string toString() const {
        const char* levelStr = "INFO";
        switch (level) {
            case LogLevel::Info:    levelStr = "INFO";  break;
            case LogLevel::Warning: levelStr = "WARN";  break;
            case LogLevel::Error:   levelStr = "ERROR"; break;
        }
        std::ostringstream oss;
        oss << "[" << levelStr << "] " << message;
        return oss.str();
    }
};

// ============================================================
// SECTION 7: MEMORY SYSTEM
// ============================================================

// ------------------------------------------------------------
// MemorySystem: the unified facade.
// ------------------------------------------------------------
template <typename ObjectT, std::size_t ObjectN = 64, std::size_t LogN = 128>
class MemorySystem {
private:
    Arena m_arena;
    SlabAllocator<> m_slabAllocator;
    FreeList m_freeList;
    ObjectPool<ObjectT, ObjectN> m_objectPool;
    RingBuffer<LogEntry, LogN> m_logBuffer;

    std::size_t m_totalObjectsAcquired = 0;
    std::size_t m_totalObjectsReleased = 0;
    std::size_t m_totalLogsWritten = 0;

    void log(LogLevel level, const std::string& message) {
        m_logBuffer.push(LogEntry(level, message));
        ++m_totalLogsWritten;
    }

public:
    explicit MemorySystem(std::size_t arenaSize = 1 << 20)
        : m_arena(arenaSize)
        , m_slabAllocator(m_arena)
        , m_freeList(m_arena)
        , m_objectPool()
        , m_logBuffer()
    {
        log(LogLevel::Info, "MemorySystem initialized");
        log(LogLevel::Info, "Arena size: " + std::to_string(arenaSize) + " bytes");
    }

    ~MemorySystem() {
        // Arena destructor releases all raw memory.
        // ObjectPool destructor calls destructors of live objects.
    }

    MemorySystem(const MemorySystem&) = delete;
    MemorySystem& operator=(const MemorySystem&) = delete;

    template <typename... Args>
    typename ObjectPool<ObjectT, ObjectN>::Ptr acquireObject(Args&&... args) {
        ++m_totalObjectsAcquired;

        auto ptr = m_objectPool.acquire(std::forward<Args>(args)...);

        if (ptr) {
            log(LogLevel::Info, "Object acquired");
        } else {
            log(LogLevel::Error, "Failed to acquire object (pool exhausted)");
        }

        return ptr;
    }

    void* allocateBytes(std::size_t size) {
        void* ptr = m_freeList.allocate(size);
        if (ptr) {
            log(LogLevel::Info, "Bytes allocated: " + std::to_string(size));
        } else {
            log(LogLevel::Error, "Failed to allocate bytes");
        }
        return ptr;
    }

    void deallocateBytes(void* ptr) {
        m_freeList.deallocate(ptr);
        log(LogLevel::Info, "Bytes deallocated");
    }

    void* allocateSmall(std::size_t size) {
        void* ptr = m_slabAllocator.allocate(size);
        if (ptr) {
            log(LogLevel::Info, "Small allocation: " + std::to_string(size));
        } else {
            log(LogLevel::Warning, "Small allocation failed");
        }
        return ptr;
    }

    void deallocateSmall(void* ptr, std::size_t size) {
        m_slabAllocator.deallocate(ptr, size);
    }

    void logInfo(const std::string& msg)    { log(LogLevel::Info, msg);    }
    void logWarning(const std::string& msg) { log(LogLevel::Warning, msg); }
    void logError(const std::string& msg)   { log(LogLevel::Error, msg);   }

    void printLogs(std::size_t count = 10) const {
        std::cout << "\n=== Last " << count << " log entries ===\n";
        std::size_t printed = 0;
        m_logBuffer.forEach([&](const LogEntry& entry) {
            if (printed >= count) return;
            std::cout << entry.toString() << "\n";
            ++printed;
        });
        std::cout << "===============================\n";
    }

    void printStats() const {
        std::cout << "\n=======================================|\n";
        std::cout << "|       MEMORY SYSTEM STATISTICS       |\n";
        std::cout << "=========================================\n";

        std::cout << "\n[Arena]\n";
        std::cout << "  Total:     " << m_arena.size() << " bytes\n";
        std::cout << "  Used:      " << m_arena.used() << " bytes\n";
        std::cout << "  Remaining: " << m_arena.remaining() << " bytes\n";

        std::cout << "\n[FreeList]\n";
        std::cout << "  Allocated: " << m_freeList.allocated() << " bytes\n";
        std::cout << "  Peak:      " << m_freeList.peak() << " bytes\n";

        std::cout << "\n[SlabAllocator]\n";
        std::cout << "  Allocations:   " << m_slabAllocator.totalAllocations() << "\n";
        std::cout << "  Deallocations: " << m_slabAllocator.totalDeallocations() << "\n";

        std::cout << "\n[ObjectPool]\n";
        std::cout << "  Total:     " << m_objectPool.size() << "\n";
        std::cout << "  In use:    " << m_objectPool.inUse() << "\n";
        std::cout << "  Available: " << m_objectPool.available() << "\n";
        std::cout << "  Max used:  " << m_objectPool.maxUsed() << "\n";

        std::cout << "\n[LogBuffer]\n";
        std::cout << "  Size:      " << m_logBuffer.size()
                  << " / " << m_logBuffer.capacity() << "\n";
        std::cout << "  Total:     " << m_logBuffer.totalPushed() << "\n";

        std::cout << "\n[System counters]\n";
        std::cout << "  Objects acquired: " << m_totalObjectsAcquired << "\n";
        std::cout << "  Objects released: " << m_totalObjectsReleased << "\n";
        std::cout << "  Logs written:     " << m_totalLogsWritten << "\n";

        std::cout << "============================================\n";
    }

    Arena& arena() { return m_arena; }
    SlabAllocator<>& slabAllocator() { return m_slabAllocator; }
    FreeList& freeList() { return m_freeList; }
    ObjectPool<ObjectT, ObjectN>& objectPool() { return m_objectPool; }
    RingBuffer<LogEntry, LogN>& logBuffer() { return m_logBuffer; }
};

} // namespace memsys

// ============================================================
// SECTION 8: SELF-TEST (optional)
// ============================================================

#ifdef MEMORY_SYSTEM_SELF_TEST

#include <cstring>

namespace memsys {

struct TestNote {
    int  id;
    char title[64];
    char body[192];

    TestNote(int i, const char* t, const char* b) : id(i) {
        std::strncpy(title, t, sizeof(title) - 1);
        title[sizeof(title) - 1] = '\0';
        std::strncpy(body, b, sizeof(body) - 1);
        body[sizeof(body) - 1] = '\0';
        std::cout << "[TestNote " << id << "] constructed\n";
    }

    ~TestNote() {
        std::cout << "[TestNote " << id << "] destructed\n";
    }

    void print() const {
        std::cout << "  #" << id << "  \"" << title << "\"\n"
                  << "        " << body << "\n";
    }
};

void test_arena() {
    std::cout << ">>> test_arena\n";
    Arena a(256);
    assert(a.size() == 256);
    assert(a.used() == 0);
    assert(a.remaining() == 256);

    void* p1 = a.allocate(16);
    assert(p1 != nullptr);
    assert(a.used() >= 16);

    void* p2 = a.allocate(32, 8);
    assert(p2 != nullptr);

    void* p3 = a.allocate(1024);
    assert(p3 == nullptr);

    // invalid alignment
    void* p4 = a.allocate(8, 3);
    assert(p4 == nullptr);

    a.reset();
    assert(a.used() == 0);
    assert(a.remaining() == 256);
}

void test_freelist() {
    std::cout << ">>> test_freelist\n";
    Arena a(1024);
    FreeList fl(a);
    assert(fl.valid());

    void* p1 = fl.allocate(64);
    assert(p1 != nullptr);
    void* p2 = fl.allocate(128);
    assert(p2 != nullptr);
    assert(fl.allocated() > 0);

    fl.deallocate(p1);
    fl.deallocate(p2);
    assert(fl.allocated() == 0);

    // reuse after free
    void* p3 = fl.allocate(64);
    assert(p3 != nullptr);
    fl.deallocate(p3);
}

void test_slab() {
    std::cout << ">>> test_slab\n";
    Arena a(64 * 1024);
    SlabAllocator<> sa(a);

    void* p1 = sa.allocate(8);
    assert(p1 != nullptr);
    void* p2 = sa.allocate(16);
    assert(p2 != nullptr);
    assert(sa.totalAllocations() >= 2);

    sa.deallocate(p1, 8);
    sa.deallocate(p2, 16);
    assert(sa.totalDeallocations() >= 2);
}

void test_ringbuffer() {
    std::cout << ">>> test_ringbuffer\n";
    RingBuffer<int, 4> rb;
    assert(rb.empty());
    assert(!rb.full());

    rb.push(1);
    rb.push(2);
    rb.push(3);
    rb.push(4);
    assert(rb.full());
    assert(rb.size() == 4);

    rb.push(5); // overwrites oldest
    assert(rb.size() == 4);
    assert(rb.totalPushed() == 5);

    auto v = rb.pop();
    assert(v.has_value());
    assert(*v == 2); // oldest remaining after overwrite
}

void test_objectpool() {
    std::cout << ">>> test_objectpool\n";
    ObjectPool<TestNote, 4> pool;
    assert(pool.available() == 4);

    auto n1 = pool.acquire(1, "A", "body");
    auto n2 = pool.acquire(2, "B", "body");
    assert(pool.inUse() == 2);

    n1.reset();
    assert(pool.inUse() == 1);

    n2.reset();
    assert(pool.inUse() == 0);
}

void test_memorysystem() {
    std::cout << ">>> test_memorysystem\n";
    MemorySystem<TestNote, 8, 16> sys(256 * 1024);

    auto n1 = sys.acquireObject(1, "X", "body");
    assert(n1 != nullptr);

    void* bytes = sys.allocateBytes(128);
    assert(bytes != nullptr);
    sys.deallocateBytes(bytes);

    void* small = sys.allocateSmall(16);
    assert(small != nullptr);
    sys.deallocateSmall(small, 16);

    sys.logInfo("test log");
}

void runSelfTest() {
    std::cout << "=== MemorySystem self-test ===\n\n";

    test_arena();
    test_freelist();
    test_slab();
    test_ringbuffer();
    test_objectpool();
    test_memorysystem();

    std::cout << "\n=== MemorySystem self-test: all tests passed ===\n";
}

} // namespace memsys

int main() {
    memsys::runSelfTest();
    return 0;
}

#endif // MEMORY_SYSTEM_SELF_TEST
