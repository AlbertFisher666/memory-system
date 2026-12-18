# memory-system

A low-level, unified memory management system in C++.

The whole system lives in a single file, MemorySystem.cpp, in the
namespace memsys. It combines several allocators and data structures
into one coherent toolkit:

- Arena          - a raw contiguous memory region
- BlockHeader    - metadata for each memory block
- FreeList       - first-fit allocator with coalescing
- SlabAllocator  - multiple size classes for small objects
- ObjectPool     - typed pools with automatic return
- RingBuffer     - circular buffer for logs and events
- MemorySystem   - facade that ties everything together

The system is designed for low-level control:

- Manual alignment
- Explicit destructor calls
- Raw byte manipulation
- Custom metadata headers

## Requirements

- A C++17 compiler (g++ or clang++)
- make (optional, for the Makefile)

## Contracts and limitations

- `FreeList::deallocate` accepts only pointers returned by `allocate()`;
  interior or unrelated pointers are undefined behavior.
- `SlabAllocator` guarantees alignment up to `alignof(void*)`;
  for stricter alignment, use `Arena`/`FreeList` or align manually.
- `SlabAllocator::deallocate` requires the same `size` that was passed
  to `allocate`; a wrong size is undefined behavior.
- `ObjectPool::release` accepts only pointers returned by `acquire()`;
  an unrelated pointer is a no-op (not UB, but the error is silent).
- `ObjectPool` `Ptr` must be destroyed before the pool; otherwise the
  deleter calls `release()` on a destroyed pool (UB).
- `RingBuffer::clear()` resets head, tail, and count; `totalPushed()`
  is not reset.

## Self-test

MemorySystem.cpp contains a built-in self-test that is compiled only
when MEMORY_SYSTEM_SELF_TEST is defined.

    make test

This builds memsys_test and runs it. The self-test covers:
- Arena allocation and alignment
- FreeList allocation, splitting, coalescing
- SlabAllocator per-size slabs
- RingBuffer push/pop and overwrite
- ObjectPool acquire/release
- MemorySystem facade (allocateBytes, allocateSmall, logging)

Without the define, the file is a pure library with no main().

## Using in Your Own Project

    #include "MemorySystem.cpp"

    using namespace memsys;

    // ... use MemorySystem, Arena, FreeList, etc.

Compile with:

    g++ -std=c++17 -O2 my_program.cpp -o my_program

## Relation to vfs-memsys

This library is used by the vfs-memsys project as its allocator
layer. The header vfs_memsys.hpp in that project includes
MemorySystem.cpp from this repository.

## Hardening

- Arena: overflow-safe size checks, alignment validation, nothrow allocation
- FreeList: overflow-safe split, double-free guard, boundary check
- BlockHeader: static_assert on alignment

## Project Layout

    MemorySystem.cpp            the whole library in one file
    Makefile                    builds and runs the self-test
    README.md                   this document
    LICENSE                     GPLv3 license text
    .github/workflows/ci.yml    build + self-test on push (CI)

## Version

v1.0.1 - after cosmetic refactor (ASCII comments, CI). Logic unchanged from v1.0.

## License

This project is licensed under the **GNU General Public License v3.0 (GPLv3)**.

**Note on prior versions:** Versions of this project released prior to this change were licensed under the MIT License. The rights granted for those prior versions under the MIT License remain in effect and cannot be revoked. Only new versions released under GPLv3 are subject to GPLv3 terms.
