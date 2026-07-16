#include <algorithm>
#include <cctype>
#include <dlfcn.h>
#include <fstream>
#include <unordered_set>

#include <UE4SS/Platform/Linux/ModLoader.hpp>

namespace
{
    auto trim(std::string text) -> std::string
    {
        auto is_space = [](unsigned char c) { return std::isspace(c) != 0; };
        text.erase(text.begin(), std::find_if_not(text.begin(), text.end(), is_space));
        text.erase(std::find_if_not(text.rbegin(), text.rend(), is_space).base(), text.end());
        return text;
    }

    auto log(const UE4SSLinuxHostV1& host, uint32_t level, std::string_view text) -> void
    {
        if (host.log)
        {
            host.log(host.host_context, level, text.data(), static_cast<uint32_t>(text.size()));
        }
    }

    auto enabled_mods(const std::filesystem::path& mods_directory) -> std::vector<std::string>
    {
        std::vector<std::string> result;
        std::unordered_set<std::string> seen;
        std::ifstream list{mods_directory / "mods.txt"};
        for (std::string line; std::getline(list, line);)
        {
            if (line.contains(';')) { continue; }
            const auto separator = line.find(':');
            if (separator == std::string::npos) { continue; }
            auto name = trim(line.substr(0, separator));
            auto value = trim(line.substr(separator + 1));
            if (!name.empty() && !value.empty() && value.front() == '1' && seen.insert(name).second)
            {
                result.emplace_back(std::move(name));
            }
        }

        std::vector<std::string> marker_enabled;
        std::error_code error;
        for (const auto& entry : std::filesystem::directory_iterator{mods_directory, error})
        {
            if (entry.is_directory() && std::filesystem::exists(entry.path() / "enabled.txt"))
            {
                marker_enabled.emplace_back(entry.path().filename().string());
            }
        }
        std::sort(marker_enabled.begin(), marker_enabled.end());
        for (auto& name : marker_enabled)
        {
            if (seen.insert(name).second) { result.emplace_back(std::move(name)); }
        }
        return result;
    }

    auto module_path(const std::filesystem::path& mod_directory, std::string_view name) -> std::filesystem::path
    {
        const auto libraries = mod_directory / "dlls";
        const std::filesystem::path candidates[] = {
            libraries / "main.so",
            libraries / (std::string{name} + ".so"),
            libraries / ("lib" + std::string{name} + ".so"),
        };
        for (const auto& candidate : candidates)
        {
            if (std::filesystem::is_regular_file(candidate)) { return candidate; }
        }
        return {};
    }
}

namespace RC::Linux
{
    ModLoader::~ModLoader()
    {
        for (auto mod = m_mods.rbegin(); mod != m_mods.rend(); ++mod)
        {
            if (mod->api.shutdown) { mod->api.shutdown(mod->api.mod_context); }
            if (mod->module) { dlclose(mod->module); }
        }
    }

    auto ModLoader::load(const std::filesystem::path& mods_directory, const UE4SSLinuxHostV1& host) -> void
    {
        std::error_code error;
        if (!std::filesystem::is_directory(mods_directory, error))
        {
            log(host, UE4SS_MOD_LOG_WARNING, "Mods directory not found: " + mods_directory.string());
            return;
        }

        for (const auto& name : enabled_mods(mods_directory))
        {
            const auto path = module_path(mods_directory / name, name);
            if (path.empty())
            {
                log(host, UE4SS_MOD_LOG_WARNING, "Enabled mod " + name + " has no dlls/main.so");
                continue;
            }

            dlerror();
            void* module = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
            if (!module)
            {
                const char* error_text = dlerror();
                log(host, UE4SS_MOD_LOG_ERROR,
                    "Failed to load mod " + name + ": " + (error_text ? error_text : "unknown dlopen error"));
                continue;
            }

            dlerror();
            auto init = reinterpret_cast<UE4SSLinuxModInitV1>(dlsym(module, UE4SS_LINUX_MOD_INIT_SYMBOL));
            const char* symbol_error = dlerror();
            if (!init || symbol_error)
            {
                log(host, UE4SS_MOD_LOG_ERROR, "Mod " + name + " does not export " UE4SS_LINUX_MOD_INIT_SYMBOL);
                dlclose(module);
                continue;
            }

            UE4SSLinuxModV1 api{};
            api.api_version = UE4SS_LINUX_MOD_API_VERSION;
            api.struct_size = sizeof(api);
            const int32_t status = init(&host, &api);
            if (status != UE4SS_MOD_OK || api.api_version != UE4SS_LINUX_MOD_API_VERSION ||
                api.struct_size < sizeof(UE4SSLinuxModV1))
            {
                log(host, UE4SS_MOD_LOG_ERROR, "Mod " + name + " rejected Linux mod API v1");
                dlclose(module);
                continue;
            }

            m_mods.push_back({name, module, api});
            log(host, UE4SS_MOD_LOG_INFO, "Loaded Linux mod " + name + " from " + path.string());
        }
    }

    auto ModLoader::dispatch_chat(UE4SSControllerHandle sender, uint32_t sender_flags, std::string_view message) const -> bool
    {
        const UE4SSChatEventV1 event{
            .struct_size = sizeof(UE4SSChatEventV1),
            .sender_flags = sender_flags,
            .sender = sender,
            .message = message.data(),
            .message_length = static_cast<uint32_t>(message.size()),
        };
        for (const auto& mod : m_mods)
        {
            if (mod.api.on_chat && mod.api.on_chat(mod.api.mod_context, &event) == UE4SS_MOD_CHAT_CONSUME)
            {
                return true;
            }
        }
        return false;
    }
}
