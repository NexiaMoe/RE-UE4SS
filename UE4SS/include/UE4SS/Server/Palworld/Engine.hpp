#pragma once

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <string>
#include <vector>
#include <sys/mman.h>
#include <UE4SS/Platform/Linux/ElfSymbolTable.hpp>

class MemMap
{
public:
    void load(bool rw_only = false)
    {
        ranges_.clear();
        FILE* f = std::fopen("/proc/self/maps", "r");
        if (!f) { return; }
        char line[512];
        while (std::fgets(line, sizeof(line), f))
        {
            uint64_t start, end;
            char perms[8];
            if (std::sscanf(line, "%lx-%lx %7s", &start, &end, perms) == 3 && perms[0] == 'r')
            {
                if (rw_only && perms[1] != 'w') { continue; }
                ranges_.emplace_back(start, end);
            }
        }
        std::fclose(f);
    }

    auto range_end(uint64_t addr) const -> uint64_t
    {
        auto it = std::upper_bound(ranges_.begin(), ranges_.end(), std::make_pair(addr + 1, uint64_t{0}));
        if (it == ranges_.begin()) { return 0; }
        --it;
        if (addr < it->first || addr >= it->second) { return 0; }
        return it->second;
    }

    auto readable(uint64_t addr) const -> bool
    {
        auto it = std::upper_bound(ranges_.begin(), ranges_.end(), std::make_pair(addr + 1, uint64_t{0}));
        if (it == ranges_.begin()) { return false; }
        --it;
        return addr >= it->first && addr < it->second;
    }

    auto readable_range(uint64_t addr, uint64_t size) const -> bool
    {
        return readable(addr) && readable(addr + size - 1);
    }

    auto ranges() const -> const std::vector<std::pair<uint64_t, uint64_t>>& { return ranges_; }

private:
    std::vector<std::pair<uint64_t, uint64_t>> ranges_;
};

namespace engine
{

constexpr uint64_t GUOBJECT_ARRAY = 0xc11b580;
constexpr int32_t FUOBJECT_ITEM_SIZE = 0x18;
constexpr int32_t ELEMENTS_PER_CHUNK = 64 * 1024;
constexpr int32_t PROCESSEVENT_VTABLE_SLOT = 77;
constexpr int32_t OFF_OBJECT_FLAGS = 0x8;
constexpr int32_t OFF_CLASS_PRIVATE = 0x10;
constexpr int32_t OFF_UFIELD_NEXT = 0x28;
constexpr int32_t OFF_USTRUCT_CHILDREN = 0x48;
constexpr int32_t OFF_UCLASS_CDO = 0x110;

struct FUObjectItem
{
    void* object;
    int32_t flags;
    int32_t cluster_root_index;
    int32_t serial_number;
};

struct FUObjectArrayLayout
{
    uint8_t pad0[0x10];
    FUObjectItem** chunks;
    int32_t num_elements;
    int32_t num_chunks;
};

inline auto guobject_array() -> FUObjectArrayLayout*
{
    return reinterpret_cast<FUObjectArrayLayout*>(GUOBJECT_ARRAY);
}

inline auto chunks_field() -> uint64_t&
{
    static uint64_t field = GUOBJECT_ARRAY + 0x10;
    return field;
}

inline auto chunks_ptr() -> FUObjectItem**
{
    return *reinterpret_cast<FUObjectItem***>(chunks_field());
}

inline auto get_object(int32_t index) -> void*
{
    auto** chunks = chunks_ptr();
    if (!chunks) { return nullptr; }
    auto* chunk = chunks[index / ELEMENTS_PER_CHUNK];
    if (!chunk) { return nullptr; }
    return chunk[index % ELEMENTS_PER_CHUNK].object;
}

inline auto chunk_at(int32_t chunk_index) -> FUObjectItem*
{
    auto** chunks = chunks_ptr();
    if (!chunks) { return nullptr; }
    auto* chunk = chunks[chunk_index];
    auto addr = reinterpret_cast<uint64_t>(chunk);
    if (addr < 0x10000 || addr > 0x7fffffffffff) { return nullptr; }
    return chunk;
}

inline auto count_valid(int32_t max_scan) -> int32_t
{
    int32_t count = 0;
    for (int32_t i = 0; i < max_scan; ++i)
    {
        auto* chunk = chunk_at(i / ELEMENTS_PER_CHUNK);
        if (!chunk) { break; }
        if (chunk[i % ELEMENTS_PER_CHUNK].object) { ++count; }
    }
    return count;
}

template <typename F>
inline auto for_each_object(int32_t max_scan, F&& fn) -> void
{
    for (int32_t i = 0; i < max_scan; ++i)
    {
        auto* chunk = chunk_at(i / ELEMENTS_PER_CHUNK);
        if (!chunk) { break; }
        void* obj = chunk[i % ELEMENTS_PER_CHUNK].object;
        if (obj) { fn(i, obj); }
    }
}

class VtableNamer
{
public:
    void build(const SymbolTable& table)
    {
        for (const auto& [name, addr] : table.symbols)
        {
            if (name.compare(0, 4, "_ZTV") == 0)
            {
                entries_.emplace_back(addr, name);
            }
        }
        std::sort(entries_.begin(), entries_.end());
    }

    auto lookup(void* vtable) const -> const std::string*
    {
        auto addr = reinterpret_cast<uint64_t>(vtable);
        auto it = std::upper_bound(entries_.begin(), entries_.end(), std::make_pair(addr + 1, std::string()));
        if (it == entries_.begin()) { return nullptr; }
        --it;
        return &it->second;
    }

private:
    std::vector<std::pair<uint64_t, std::string>> entries_;
};

using processevent_t = void (*)(void* self, void* function, void* parms);

inline auto vtable_of(void* obj) -> void**
{
    return *reinterpret_cast<void***>(obj);
}

inline auto hook_vtable_slot(void* vtable_symbol_addr, int32_t slot, void* hook_fn, processevent_t& original_out) -> bool
{
    auto** vtable = reinterpret_cast<void**>(reinterpret_cast<uint64_t>(vtable_symbol_addr) + 16);
    original_out = reinterpret_cast<processevent_t>(vtable[slot]);
    uintptr_t page = reinterpret_cast<uintptr_t>(&vtable[slot]) & ~0xfffULL;
    if (mprotect(reinterpret_cast<void*>(page), 0x2000, PROT_READ | PROT_WRITE | PROT_EXEC) != 0)
    {
        return false;
    }
    vtable[slot] = hook_fn;
    return true;
}

}
