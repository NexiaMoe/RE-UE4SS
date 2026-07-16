#include <cstdio>
#include <UE4SS/Platform/Linux/ElfSymbolTable.hpp>

int main(int argc, char** argv)
{
    if (argc < 2)
    {
        std::fprintf(stderr, "usage: symdump <binary> [mangled...]\n");
        return 1;
    }
    SymbolTable table;
    if (!SymbolTable::from_file(argv[1], table))
    {
        std::fprintf(stderr, "failed to parse %s\n", argv[1]);
        return 1;
    }
    std::printf("build-id: %s\n", table.build_id.empty() ? "unavailable" : table.build_id.c_str());
    std::printf("file-size: %lu\n", static_cast<unsigned long>(table.file_size));
    std::printf("symbols: %zu\n", table.symbols.size());
    for (int i = 2; i < argc; ++i)
    {
        uint64_t addr = table.find(argv[i]);
        std::printf("%s = %p\n", argv[i], reinterpret_cast<void*>(addr));
    }
    return 0;
}
