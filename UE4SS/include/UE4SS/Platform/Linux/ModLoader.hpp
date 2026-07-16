#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <UE4SS/Mod/LinuxModApi.h>

namespace RC::Linux
{
    class ModLoader
    {
    public:
        ~ModLoader();

        auto load(const std::filesystem::path& mods_directory, const UE4SSLinuxHostV1& host) -> void;
        auto dispatch_chat(UE4SSControllerHandle sender, uint32_t sender_flags, std::string_view message) const -> bool;

    private:
        struct LoadedMod
        {
            std::string name;
            void* module{};
            UE4SSLinuxModV1 api{};
        };

        std::vector<LoadedMod> m_mods;
    };
}
