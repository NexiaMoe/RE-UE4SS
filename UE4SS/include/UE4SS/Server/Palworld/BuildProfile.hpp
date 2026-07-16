#pragma once

#include <array>
#include <cstdint>
#include <string_view>

namespace RC::Palworld
{
    struct BuildProfile
    {
        std::string_view build_id;
        uint64_t file_size;
        std::string_view game_version;
    };

    inline constexpr std::array supported_builds{
        BuildProfile{
            .build_id = "7f7e167407984ec3",
            .file_size = 196285592,
            .game_version = "v1.0.1.100619",
        },
    };

    inline auto find_build(std::string_view build_id, uint64_t file_size) -> const BuildProfile*
    {
        for (const auto& build : supported_builds)
        {
            if (build.build_id == build_id && build.file_size == file_size) { return &build; }
        }
        return nullptr;
    }
}
