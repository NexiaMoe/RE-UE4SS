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

        auto load(const std::filesystem::path& mods_directory, const UE4SSLinuxHostV2& host) -> void;
        auto dispatch_process_event(const UE4SSProcessEventV1& event, bool reverse = false) const -> void;

    private:
        struct LoadedMod
        {
            std::string name;
            void* module{};
            UE4SSLinuxModV2 api{};
        };

        std::vector<LoadedMod> m_mods;
    };
}
