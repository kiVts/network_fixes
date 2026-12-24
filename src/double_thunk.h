#pragma once
#include "preserving_thunk.h"

namespace double_thunk {

inline size_t write(uint8_t* at, const void* impl)
{
    using preserving_thunk::kFrame, preserving_thunk::kGprs, preserving_thunk::kXmms;
    const uint8_t rex[6] = {0x48, 0x48, 0x4C, 0x4C, 0x4C, 0x4C};
    const uint8_t modrm[6] = {0x4C, 0x54, 0x44, 0x4C, 0x54, 0x5C};
    preserving_thunk::Emit e{at};
    e.b({0x55});
    e.b({0x48, 0x89, 0xE5});
    e.b({0x48, 0x83, 0xE4, 0xF0});
    e.b({0x48, 0x81, 0xEC});
    e.d32(kFrame);
    for (int r = 0; r < 6; r++) e.b({rex[r], 0x89, modrm[r], 0x24, uint8_t(kGprs + 8 * r)});
    for (int x = 1; x < 6; x++) {
        e.b({0xF3, 0x0F, 0x7F, uint8_t(0x84 | x << 3), 0x24});
        e.d32(kXmms + 16 * x);
    }
    e.b({0x48, 0xB8});
    e.d64(reinterpret_cast<uint64_t>(impl));
    e.b({0xFF, 0xD0});
    for (int x = 1; x < 6; x++) {
        e.b({0xF3, 0x0F, 0x6F, uint8_t(0x84 | x << 3), 0x24});
        e.d32(kXmms + 16 * x);
    }
    for (int r = 0; r < 6; r++) e.b({rex[r], 0x8B, modrm[r], 0x24, uint8_t(kGprs + 8 * r)});
    e.b({0x48, 0x8D, 0x65, 0x00});
    e.b({0x5D});
    e.b({0xC3});                   // ret
    return static_cast<size_t>(e.p - at);
}

// As preserving_thunk::build: a block of its own (never freed), unwind data registered, read+execute; nullptr on failure.
inline void* build(const void* impl)
{
    using preserving_thunk::kBlock, preserving_thunk::kFunctionAt, preserving_thunk::kPrologSize, preserving_thunk::kUnwindAt;
    auto* block = static_cast<uint8_t*>(VirtualAlloc(nullptr, kBlock, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!block) return nullptr;
    const size_t size = write(block, impl);
    const uint8_t unwind[8] = {0x01, kPrologSize, 2, 0x05, 0x04, 0x03, 0x01, 0x50};
    memcpy(block + kUnwindAt, unwind, sizeof unwind);
    auto* function = reinterpret_cast<RUNTIME_FUNCTION*>(block + kFunctionAt);
    function->BeginAddress = 0;
    function->EndAddress = static_cast<DWORD>(size);
    function->UnwindData = static_cast<DWORD>(kUnwindAt);
    DWORD old = 0;
    if (size > kUnwindAt || !VirtualProtect(block, kBlock, PAGE_EXECUTE_READ, &old) ||
        !RtlAddFunctionTable(function, 1, reinterpret_cast<DWORD64>(block))) {
        VirtualFree(block, 0, MEM_RELEASE);
        return nullptr;
    }
    FlushInstructionCache(GetCurrentProcess(), block, size);
    return block;
}

} // namespace double_thunk
