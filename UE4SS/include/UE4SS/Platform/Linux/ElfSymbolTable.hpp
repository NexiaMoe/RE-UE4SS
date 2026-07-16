#pragma once

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>
#include <elf.h>

class SymbolTable
{
public:
    std::unordered_map<std::string, uint64_t> symbols;

    static auto from_file(const char* path, SymbolTable& out) -> bool
    {
        FILE* f = std::fopen(path, "rb");
        if (!f) { return false; }
        std::fseek(f, 0, SEEK_END);
        long size = std::ftell(f);
        std::fseek(f, 0, SEEK_SET);
        std::vector<uint8_t> buf(static_cast<size_t>(size));
        if (std::fread(buf.data(), 1, buf.size(), f) != buf.size())
        {
            std::fclose(f);
            return false;
        }
        std::fclose(f);
        return from_memory(buf.data(), buf.size(), out);
    }

    static auto from_memory(const uint8_t* base, size_t size, SymbolTable& out) -> bool
    {
        if (size < sizeof(Elf64_Ehdr)) { return false; }
        auto* ehdr = reinterpret_cast<const Elf64_Ehdr*>(base);
        if (std::memcmp(ehdr->e_ident, ELFMAG, SELFMAG) != 0) { return false; }
        if (ehdr->e_ident[EI_CLASS] != ELFCLASS64) { return false; }

        auto* shdrs = reinterpret_cast<const Elf64_Shdr*>(base + ehdr->e_shoff);
        const Elf64_Shdr* dynsym = nullptr;
        const Elf64_Shdr* dynstr = nullptr;
        for (int i = 0; i < ehdr->e_shnum; ++i)
        {
            if (shdrs[i].sh_type == SHT_DYNSYM)
            {
                dynsym = &shdrs[i];
                dynstr = &shdrs[shdrs[i].sh_link];
                break;
            }
        }
        if (!dynsym || !dynstr) { return false; }
        if (dynsym->sh_offset + dynsym->sh_size > size) { return false; }
        if (dynstr->sh_offset + dynstr->sh_size > size) { return false; }

        auto* syms = reinterpret_cast<const Elf64_Sym*>(base + dynsym->sh_offset);
        auto* strs = reinterpret_cast<const char*>(base + dynstr->sh_offset);
        size_t count = dynsym->sh_size / sizeof(Elf64_Sym);
        for (size_t i = 0; i < count; ++i)
        {
            const auto& s = syms[i];
            if (s.st_shndx == SHN_UNDEF || s.st_value == 0 || s.st_name == 0) { continue; }
            if (s.st_name >= dynstr->sh_size) { continue; }
            out.symbols.emplace(strs + s.st_name, s.st_value);
        }
        return true;
    }

    auto find(const char* mangled) const -> uint64_t
    {
        auto it = symbols.find(mangled);
        return it != symbols.end() ? it->second : 0;
    }

    auto find_prefix(const char* prefix) const -> std::vector<std::pair<std::string, uint64_t>>
    {
        std::vector<std::pair<std::string, uint64_t>> out;
        size_t len = std::strlen(prefix);
        for (const auto& [name, addr] : symbols)
        {
            if (name.compare(0, len, prefix) == 0) { out.emplace_back(name, addr); }
        }
        return out;
    }
};
