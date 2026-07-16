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
    std::string build_id;
    uint64_t file_size{};

    static auto from_file(const char* path, SymbolTable& out) -> bool
    {
        FILE* f = std::fopen(path, "rb");
        if (!f) { return false; }
        std::fseek(f, 0, SEEK_END);
        long size = std::ftell(f);
        if (size <= 0)
        {
            std::fclose(f);
            return false;
        }
        std::fseek(f, 0, SEEK_SET);
        std::vector<uint8_t> buf(static_cast<size_t>(size));
        if (std::fread(buf.data(), 1, buf.size(), f) != buf.size())
        {
            std::fclose(f);
            return false;
        }
        std::fclose(f);
        out.file_size = buf.size();
        return from_memory(buf.data(), buf.size(), out);
    }

    static auto from_memory(const uint8_t* base, size_t size, SymbolTable& out) -> bool
    {
        out.symbols.clear();
        out.build_id.clear();
        if (size < sizeof(Elf64_Ehdr)) { return false; }
        auto* ehdr = reinterpret_cast<const Elf64_Ehdr*>(base);
        if (std::memcmp(ehdr->e_ident, ELFMAG, SELFMAG) != 0) { return false; }
        if (ehdr->e_ident[EI_CLASS] != ELFCLASS64) { return false; }
        if (ehdr->e_ident[EI_DATA] != ELFDATA2LSB || ehdr->e_shentsize != sizeof(Elf64_Shdr)) { return false; }
        if (ehdr->e_shoff > size || ehdr->e_shnum > (size - ehdr->e_shoff) / sizeof(Elf64_Shdr)) { return false; }

        auto* shdrs = reinterpret_cast<const Elf64_Shdr*>(base + ehdr->e_shoff);
        const Elf64_Shdr* dynsym = nullptr;
        const Elf64_Shdr* dynstr = nullptr;
        for (int i = 0; i < ehdr->e_shnum; ++i)
        {
            if (shdrs[i].sh_type != SHT_NOBITS &&
                (shdrs[i].sh_offset > size || shdrs[i].sh_size > size - shdrs[i].sh_offset))
            {
                return false;
            }
            if (shdrs[i].sh_type == SHT_DYNSYM)
            {
                if (shdrs[i].sh_link >= ehdr->e_shnum) { return false; }
                dynsym = &shdrs[i];
                dynstr = &shdrs[shdrs[i].sh_link];
            }
            else if (shdrs[i].sh_type == SHT_NOTE)
            {
                size_t offset = shdrs[i].sh_offset;
                const size_t end = offset + shdrs[i].sh_size;
                while (offset + sizeof(Elf64_Nhdr) <= end)
                {
                    Elf64_Nhdr note{};
                    std::memcpy(&note, base + offset, sizeof(note));
                    offset += sizeof(note);
                    const size_t name_size = (static_cast<size_t>(note.n_namesz) + 3) & ~size_t{3};
                    const size_t desc_size = (static_cast<size_t>(note.n_descsz) + 3) & ~size_t{3};
                    if (name_size > end - offset || desc_size > end - offset - name_size) { break; }
                    const auto* name = reinterpret_cast<const char*>(base + offset);
                    const auto* desc = base + offset + name_size;
                    if (note.n_type == NT_GNU_BUILD_ID && note.n_namesz >= 3 && std::memcmp(name, "GNU", 3) == 0)
                    {
                        static constexpr char hex[] = "0123456789abcdef";
                        out.build_id.resize(static_cast<size_t>(note.n_descsz) * 2);
                        for (size_t byte = 0; byte < note.n_descsz; ++byte)
                        {
                            out.build_id[byte * 2] = hex[desc[byte] >> 4];
                            out.build_id[byte * 2 + 1] = hex[desc[byte] & 0xf];
                        }
                    }
                    offset += name_size + desc_size;
                }
            }
        }
        if (!dynsym || !dynstr) { return false; }
        if (dynsym->sh_offset + dynsym->sh_size > size) { return false; }
        if (dynstr->sh_offset + dynstr->sh_size > size) { return false; }
        if (dynsym->sh_entsize != 0 && dynsym->sh_entsize != sizeof(Elf64_Sym)) { return false; }

        auto* syms = reinterpret_cast<const Elf64_Sym*>(base + dynsym->sh_offset);
        auto* strs = reinterpret_cast<const char*>(base + dynstr->sh_offset);
        size_t count = dynsym->sh_size / sizeof(Elf64_Sym);
        for (size_t i = 0; i < count; ++i)
        {
            const auto& s = syms[i];
            if (s.st_shndx == SHN_UNDEF || s.st_value == 0 || s.st_name == 0) { continue; }
            if (s.st_name >= dynstr->sh_size) { continue; }
            const char* name = strs + s.st_name;
            if (!std::memchr(name, '\0', dynstr->sh_size - s.st_name)) { continue; }
            out.symbols.emplace(name, s.st_value);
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
