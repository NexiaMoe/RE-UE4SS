#include <cstdio>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <array>
#include <atomic>
#include <mutex>
#include <thread>
#include <chrono>
#include <unordered_set>
#include <unordered_map>
#include <vector>
#include <cxxabi.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <setjmp.h>
#include <sys/mman.h>
#include <UE4SS/Mod/LinuxModApi.h>
#include <UE4SS/Platform/Linux/ElfSymbolTable.hpp>
#include <UE4SS/Platform/Linux/ModLoader.hpp>
#include <UE4SS/Server/Palworld/BuildProfile.hpp>
#include <UE4SS/Server/Palworld/Engine.hpp>
#include <UE4SS/Server/Palworld/ModApi.h>

static sigjmp_buf g_fault_jmp;
static MemMap g_maps;
static volatile sig_atomic_t g_fault_guard = 0;

static void fault_handler(int sig, siginfo_t*, void*)
{
    if (g_fault_guard)
    {
        siglongjmp(g_fault_jmp, 1);
    }
    signal(sig, SIG_DFL);
}

static FILE* g_log = nullptr;

static void log_line(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void log_line(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(stderr, fmt, ap);
    va_end(ap);
    if (g_log)
    {
        va_start(ap, fmt);
        std::vfprintf(g_log, fmt, ap);
        va_end(ap);
        std::fflush(g_log);
    }
}

static auto demangle(const char* name) -> std::string
{
    int status = 0;
    char* out = abi::__cxa_demangle(name, nullptr, nullptr, &status);
    std::string result = (status == 0 && out) ? out : name;
    if (out) { std::free(out); }
    return result;
}

static engine::VtableNamer g_namer;
static uint64_t g_uclass_vt_addr = 0;
static uint64_t g_pal_player_controller_vt_addr = 0;
static std::unordered_set<void*> g_seen_functions;
static std::unordered_map<void*, std::string> g_player_names;
static std::unordered_map<void*, int32_t> g_pending_pal_grants;
static RC::Linux::ModLoader g_mod_loader;
static std::atomic<uint64_t> g_process_event_call_id{1};
static thread_local uint32_t g_process_event_depth = 0;

struct DeferredTask
{
    UE4SSDeferredCallbackV1 callback;
    void* context;
};
static std::mutex g_deferred_mutex;
static std::vector<DeferredTask> g_deferred_tasks;

struct PalworldChatSubscriber
{
    UE4SSPalworldChatCallbackV1 callback;
    void* context;
};
static std::mutex g_chat_subscribers_mutex;
static std::vector<PalworldChatSubscriber> g_chat_subscribers;

static auto read_safe(void* dst, uint64_t src, size_t n) -> bool
{
    static int mem_fd = open("/proc/self/mem", O_RDONLY);
    if (mem_fd < 0) { return false; }
    return pread(mem_fd, dst, n, static_cast<off_t>(src)) == static_cast<ssize_t>(n);
}

static uint64_t g_name_pool = 0xc07c0c0;
static int g_shard_bits = 16;
static bool g_pool_packed = true;

static auto decode_name(uint64_t pool, int bits, bool packed, uint32_t index, char* out, size_t out_size) -> bool
{
    (void)bits;
    (void)packed;
    uint32_t block = index >> 16;
    uint32_t offset = (index & 0xffff) * 2;
    uint64_t block_ptr;
    if (!read_safe(&block_ptr, pool + block * 8, 8) || block_ptr < 0x10000) { return false; }
    uint64_t entry = block_ptr + offset;
    uint16_t header;
    if (!read_safe(&header, entry, 2) || (header & 1)) { return false; }
    uint16_t len = (header >> 6) & 0x3ff;
    if (len == 0 || len > 64) { return false; }
    uint8_t buf[64];
    if (!read_safe(buf, entry + 2, len)) { return false; }
    int printable = 0;
    size_t olen = 0;
    for (uint16_t i = 0; i < len && olen < out_size - 1; ++i)
    {
        uint8_t c = buf[i];
        if (c >= 0x20 && c < 0x7f)
        {
            out[olen++] = static_cast<char>(c);
            ++printable;
        }
        else
        {
            out[olen++] = '.';
        }
    }
    out[olen] = 0;
    return printable * 10 / static_cast<int>(olen ? olen : 1) >= 9;
}

static auto init_name_pool() -> bool
{
    char name[80];
    int valid = 0;
    engine::for_each_object(200, [&](int32_t, void* obj)
    {
        uint32_t index;
        if (read_safe(&index, reinterpret_cast<uint64_t>(obj) + 0x18, 4) &&
            decode_name(g_name_pool, 16, true, index, name, sizeof(name)))
        {
            ++valid;
        }
    });
    log_line("[poc] FName blocks @%p validated with %d names\n", reinterpret_cast<void*>(g_name_pool), valid);
    return valid > 50;
}

static auto fname_str(uint64_t obj, char* out, size_t out_size) -> bool
{
    uint32_t index;
    if (!read_safe(&index, obj + 0x18, 4) || !g_name_pool) { return false; }
    return decode_name(g_name_pool, g_shard_bits, g_pool_packed, index, out, out_size);
}

static auto try_read_fstring(void* parms, char* out, size_t out_size) -> bool
{
    auto addr = reinterpret_cast<uint64_t>(parms);
    uint64_t data_ptr;
    int32_t nums[2];
    if (!read_safe(&data_ptr, addr, 8) || !read_safe(nums, addr + 8, 8)) { return false; }
    int32_t num = nums[0];
    int32_t max = nums[1];
    if (data_ptr < 0x10000 || num <= 0 || num > 256 || max < num) { return false; }
    uint16_t wbuf[260];
    if (!read_safe(wbuf, data_ptr, static_cast<size_t>(num) * sizeof(uint16_t))) { return false; }
    size_t len = 0;
    int printable = 0;
    for (int32_t i = 0; i < num - 1 && len < out_size - 1; ++i)
    {
        uint16_t wc = wbuf[i];
        if (wc >= 0x20 && wc < 0x7f)
        {
            out[len++] = static_cast<char>(wc);
            ++printable;
        }
        else
        {
            out[len++] = '.';
        }
    }
    out[len] = 0;
    return len > 0 && printable * 10 / static_cast<int>(len) >= 7;
}

static void* g_fn_enable_cheats = nullptr;
static void* g_fn_add_party_exp = nullptr;
static void* g_fn_teleport = nullptr;
static void* g_fn_spawn_object = nullptr;
static void* g_fn_receive_init_cheat_manager = nullptr;
static void* g_fn_get_player_controller = nullptr;
static void* g_fn_get_exp_database = nullptr;
static void* g_fn_get_pal_player_state = nullptr;
static void* g_fn_get_inventory_data = nullptr;
static void* g_fn_add_item_internal = nullptr;
static void* g_fn_count_item_num = nullptr;
static void* g_fn_create_otomo_by_name_list = nullptr;
static void* g_fn_created_otomo_callback = nullptr;
static void* g_fn_get_character_manager = nullptr;
static void* g_fn_get_individual_handle = nullptr;
static void* g_fn_get_component_by_class = nullptr;
static void* g_fn_add_otomo_to_free_slot = nullptr;
static void* g_fn_string_to_name = nullptr;
static void* g_gameplay_statics_cdo = nullptr;
static void* g_pal_utility_cdo = nullptr;
static void* g_kismet_string_library_cdo = nullptr;
static void* g_otomo_holder_class = nullptr;

static auto object_name(void* obj, char* out, size_t out_size) -> bool
{
    return obj && fname_str(reinterpret_cast<uint64_t>(obj), out, out_size);
}

static void resolve_admin_functions()
{
    engine::for_each_object(400000, [&](int32_t, void* obj)
    {
        void* cls = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(obj) + engine::OFF_CLASS_PRIVATE);
        char class_name[64] = {};
        if (!object_name(cls, class_name, sizeof(class_name)) || std::strcmp(class_name, "Function") != 0) { return; }

        char function_name[96] = {};
        if (!object_name(obj, function_name, sizeof(function_name))) { return; }
        void* outer = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(obj) + 0x20);
        char owner_name[64] = {};
        object_name(outer, owner_name, sizeof(owner_name));

        if (std::strcmp(owner_name, "PlayerController") == 0 && std::strcmp(function_name, "EnableCheats") == 0)
        {
            g_fn_enable_cheats = obj;
        }
        else if (std::strcmp(owner_name, "PalExpDatabase") == 0 && std::strcmp(function_name, "AddExpValue_forPlayerParty_Server") == 0)
        {
            g_fn_add_party_exp = obj;
        }
        else if (std::strcmp(owner_name, "PalCheatManager") == 0 && std::strcmp(function_name, "TeleportToLocation") == 0)
        {
            g_fn_teleport = obj;
        }
        else if (std::strcmp(owner_name, "GameplayStatics") == 0 && std::strcmp(function_name, "SpawnObject") == 0)
        {
            g_fn_spawn_object = obj;
        }
        else if (std::strcmp(owner_name, "CheatManager") == 0 && std::strcmp(function_name, "ReceiveInitCheatManager") == 0)
        {
            g_fn_receive_init_cheat_manager = obj;
        }
        else if (std::strcmp(owner_name, "CheatManager") == 0 && std::strcmp(function_name, "GetPlayerController") == 0)
        {
            g_fn_get_player_controller = obj;
        }
        else if (std::strcmp(owner_name, "PalUtility") == 0 && std::strcmp(function_name, "GetExpDatabase") == 0)
        {
            g_fn_get_exp_database = obj;
        }
        else if (std::strcmp(owner_name, "PalPlayerController") == 0 && std::strcmp(function_name, "GetPalPlayerState") == 0)
        {
            g_fn_get_pal_player_state = obj;
        }
        else if (std::strcmp(owner_name, "PalPlayerState") == 0 && std::strcmp(function_name, "GetInventoryData") == 0)
        {
            g_fn_get_inventory_data = obj;
        }
        else if (std::strcmp(owner_name, "PalPlayerInventoryData") == 0 && std::strcmp(function_name, "AddItem_ServerInternal") == 0)
        {
            g_fn_add_item_internal = obj;
        }
        else if (std::strcmp(owner_name, "PalPlayerInventoryData") == 0 && std::strcmp(function_name, "CountItemNum") == 0)
        {
            g_fn_count_item_num = obj;
        }
        else if (std::strcmp(owner_name, "BP_PalPlayerController_C") == 0 && std::strcmp(function_name, "CreateOtomoByNameList") == 0)
        {
            g_fn_create_otomo_by_name_list = obj;
        }
        else if (std::strcmp(owner_name, "BP_PalPlayerController_C") == 0 && std::strcmp(function_name, "CreatedOtomoIndividualHandleCallback") == 0)
        {
            g_fn_created_otomo_callback = obj;
        }
        else if (std::strcmp(owner_name, "PalUtility") == 0 && std::strcmp(function_name, "GetCharacterManager") == 0)
        {
            g_fn_get_character_manager = obj;
        }
        else if (std::strcmp(owner_name, "PalCharacterManager") == 0 && std::strcmp(function_name, "GetIndividualHandle") == 0)
        {
            g_fn_get_individual_handle = obj;
        }
        else if (std::strcmp(owner_name, "Actor") == 0 && std::strcmp(function_name, "GetComponentByClass") == 0)
        {
            g_fn_get_component_by_class = obj;
        }
        else if (std::strcmp(owner_name, "PalOtomoHolderComponentBase") == 0 && std::strcmp(function_name, "AddOtomoHandleToFreeSlot") == 0)
        {
            g_fn_add_otomo_to_free_slot = obj;
        }
        else if (std::strcmp(owner_name, "KismetStringLibrary") == 0 && std::strcmp(function_name, "Conv_StringToName") == 0)
        {
            g_fn_string_to_name = obj;
        }
    });

    engine::for_each_object(400000, [&](int32_t, void* obj)
    {
        void* cls = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(obj) + engine::OFF_CLASS_PRIVATE);
        char class_name[64] = {};
        char name[64] = {};
        if (!object_name(cls, class_name, sizeof(class_name)) || std::strcmp(class_name, "Class") != 0 ||
            !object_name(obj, name, sizeof(name)))
        {
            return;
        }
        if (std::strcmp(name, "GameplayStatics") == 0)
        {
            g_gameplay_statics_cdo = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(obj) + engine::OFF_UCLASS_CDO);
        }
        else if (std::strcmp(name, "PalUtility") == 0)
        {
            g_pal_utility_cdo = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(obj) + engine::OFF_UCLASS_CDO);
        }
        else if (std::strcmp(name, "PalOtomoHolderComponentBase") == 0)
        {
            g_otomo_holder_class = obj;
        }
        else if (std::strcmp(name, "KismetStringLibrary") == 0)
        {
            g_kismet_string_library_cdo = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(obj) + engine::OFF_UCLASS_CDO);
        }
    });

    log_line("[poc] admin functions: EnableCheats=%p AddPartyExp=%p AddItem=%p CountItem=%p CreateOtomo=%p GetCharacterManager=%p GetHandle=%p GetComponent=%p OtomoClass=%p AddOtomo=%p StringToName=%p StringLibrary=%p TeleportToLocation=%p SpawnObject=%p Init=%p GetPC=%p GetPalPS=%p GetInventory=%p GetExpDatabase=%p GameplayStatics=%p PalUtility=%p\n",
             g_fn_enable_cheats, g_fn_add_party_exp, g_fn_add_item_internal, g_fn_count_item_num,
             g_fn_create_otomo_by_name_list, g_fn_get_character_manager, g_fn_get_individual_handle,
             g_fn_get_component_by_class, g_otomo_holder_class, g_fn_add_otomo_to_free_slot,
             g_fn_string_to_name, g_kismet_string_library_cdo, g_fn_teleport,
             g_fn_spawn_object, g_fn_receive_init_cheat_manager, g_fn_get_player_controller,
             g_fn_get_pal_player_state, g_fn_get_inventory_data, g_fn_get_exp_database,
             g_gameplay_statics_cdo, g_pal_utility_cdo);
}

static auto find_name_index(std::string_view wanted, uint32_t& out) -> bool
{
    for (uint32_t block = 0; block < 1024; ++block)
    {
        uint64_t block_ptr;
        if (!read_safe(&block_ptr, g_name_pool + block * 8, 8) || block_ptr < 0x10000) { continue; }
        uint32_t offset = 0;
        while (offset + 2 < 0x20000)
        {
            uint16_t header;
            if (!read_safe(&header, block_ptr + offset, 2)) { break; }
            uint32_t len = (header >> 6) & 0x3ff;
            bool wide = header & 1;
            if (len == 0 || len > 1023) { break; }
            uint32_t bytes = len * (wide ? 2 : 1);
            if (!wide && len == wanted.size())
            {
                char name[1024];
                if (read_safe(name, block_ptr + offset + 2, len) &&
                    std::memcmp(name, wanted.data(), len) == 0)
                {
                    out = (block << 16) | (offset / 2);
                    return true;
                }
            }
            offset = (offset + 2 + bytes + 1) & ~1u;
        }
    }
    return false;
}

static auto call_process_event(void* obj, void* function, void* parms) -> bool
{
    if (!obj || !function) { return false; }
    auto process_event = reinterpret_cast<engine::processevent_t>(engine::vtable_of(obj)[engine::PROCESSEVENT_VTABLE_SLOT]);
    process_event(obj, function, parms);
    return true;
}

static auto make_name(std::string_view text, uint32_t& comparison_index) -> bool
{
    if (find_name_index(text, comparison_index)) { return true; }
    if (!g_kismet_string_library_cdo || !g_fn_string_to_name || text.empty() || text.size() > 1023)
    {
        return false;
    }
    std::vector<uint16_t> wide(text.begin(), text.end());
    wide.push_back(0);
    struct
    {
        uint16_t* string_data;
        int32_t string_num;
        int32_t string_max;
        uint32_t return_index;
        uint32_t return_number;
    } params{wide.data(), static_cast<int32_t>(wide.size()), static_cast<int32_t>(wide.size()), 0, 0};
    call_process_event(g_kismet_string_library_cdo, g_fn_string_to_name, &params);
    comparison_index = params.return_index;
    return comparison_index != 0;
}

static auto find_player_controller(std::string_view wanted_name) -> void*
{
    for (const auto& [controller, name] : g_player_names)
    {
        if (wanted_name != name)
        {
            continue;
        }
        void* vtable = nullptr;
        if (!read_safe(&vtable, reinterpret_cast<uint64_t>(controller), sizeof(vtable)) ||
            reinterpret_cast<uint64_t>(vtable) != g_pal_player_controller_vt_addr + 16)
        {
            continue;
        }
        return controller;
    }
    return nullptr;
}

static auto get_pal_player_state(void* player_controller) -> void*
{
    void* player_state = nullptr;
    call_process_event(player_controller, g_fn_get_pal_player_state, &player_state);
    return player_state;
}

struct PalDebugOtomoInfo
{
    uint32_t pal_name_index;
    uint32_t pal_name_number;
    int32_t level;
    int32_t rank;
    int32_t talent_level;
    int32_t pad14;
    void* waza_data;
    int32_t waza_num;
    int32_t waza_max;
    void* passive_data;
    int32_t passive_num;
    int32_t passive_max;
    void* status_rank_data;
    int32_t status_rank_num;
    int32_t status_rank_max;
    int32_t friendship_rank;
    uint8_t is_awakening;
    uint8_t pad4d[3];
};
static_assert(sizeof(PalDebugOtomoInfo) == 0x50);

struct ArrayParams
{
    void* data;
    int32_t num;
    int32_t max;
};
static_assert(sizeof(ArrayParams) == 0x10);

static constexpr int32_t MAX_PUBLIC_OBJECTS = 1000000;
static constexpr uint32_t MAX_PROCESS_EVENT_RECURSION = 16;

static auto read_object_item(int32_t index, engine::FUObjectItem& item) -> bool
{
    if (index < 0 || index >= MAX_PUBLIC_OBJECTS) { return false; }
    auto* chunk = engine::chunk_at(index / engine::ELEMENTS_PER_CHUNK);
    if (!chunk) { return false; }
    return read_safe(&item, reinterpret_cast<uint64_t>(&chunk[index % engine::ELEMENTS_PER_CHUNK]), sizeof(item));
}

static auto object_handle(void* object) -> UE4SSObjectHandle
{
    int32_t index = -1;
    if (!object || !read_safe(&index, reinterpret_cast<uint64_t>(object) + 0xc, sizeof(index))) { return 0; }
    engine::FUObjectItem item{};
    if (!read_object_item(index, item) || item.object != object) { return 0; }
    return (static_cast<uint64_t>(static_cast<uint32_t>(item.serial_number)) << 32) |
           static_cast<uint32_t>(index + 1);
}

static auto object_from_handle(UE4SSObjectHandle handle) -> void*
{
    const uint32_t encoded_index = static_cast<uint32_t>(handle);
    if (encoded_index == 0) { return nullptr; }
    const int32_t index = static_cast<int32_t>(encoded_index - 1);
    engine::FUObjectItem item{};
    if (!read_object_item(index, item) || !item.object ||
        static_cast<uint32_t>(item.serial_number) != static_cast<uint32_t>(handle >> 32))
    {
        return nullptr;
    }
    int32_t internal_index = -1;
    if (!read_safe(&internal_index, reinterpret_cast<uint64_t>(item.object) + 0xc, sizeof(internal_index)) ||
        internal_index != index)
    {
        return nullptr;
    }
    return item.object;
}

static auto api_view(const UE4SSUtf8ViewV1& view) -> std::string_view
{
    return view.data && view.length <= 1023 ? std::string_view{view.data, view.length} : std::string_view{};
}

static auto object_matches_name(void* object, std::string_view expected) -> bool
{
    if (expected.empty()) { return true; }
    char name[80] = {};
    return object_name(object, name, sizeof(name)) && expected == name;
}

static auto host_find_loaded_object(void*, const UE4SSLoadedObjectQueryV1* query,
                                    UE4SSObjectHandle* object_out) -> int32_t
{
    if (!query || query->struct_size < sizeof(UE4SSLoadedObjectQueryV1) || query->reserved != 0 || !object_out)
    {
        return UE4SS_MOD_INVALID_ARGUMENT;
    }
    const auto wanted_name = api_view(query->object_name);
    const auto wanted_outer = api_view(query->outer_name);
    const auto wanted_class = api_view(query->class_name);
    if (wanted_name.empty()) { return UE4SS_MOD_INVALID_ARGUMENT; }

    UE4SSObjectHandle found = 0;
    bool ambiguous = false;
    engine::for_each_object(MAX_PUBLIC_OBJECTS, [&](int32_t, void* object)
    {
        if (ambiguous || !object_matches_name(object, wanted_name)) { return; }
        void* object_class = nullptr;
        void* object_outer = nullptr;
        if ((!wanted_class.empty() &&
             (!read_safe(&object_class, reinterpret_cast<uint64_t>(object) + engine::OFF_CLASS_PRIVATE, sizeof(object_class)) ||
              !object_matches_name(object_class, wanted_class))) ||
            (!wanted_outer.empty() &&
             (!read_safe(&object_outer, reinterpret_cast<uint64_t>(object) + 0x20, sizeof(object_outer)) ||
              !object_matches_name(object_outer, wanted_outer))))
        {
            return;
        }
        const auto handle = object_handle(object);
        if (!handle) { return; }
        if (found) { ambiguous = true; }
        else { found = handle; }
    });
    if (ambiguous) { return UE4SS_MOD_AMBIGUOUS; }
    if (!found) { return UE4SS_MOD_NOT_FOUND; }
    *object_out = found;
    return UE4SS_MOD_OK;
}

static auto host_find_function(void*, UE4SSObjectHandle owner_handle, const char* name, uint32_t name_length,
                               UE4SSObjectHandle* function_out) -> int32_t
{
    void* owner = object_from_handle(owner_handle);
    auto wanted_name = name && name_length <= 1023 ? std::string_view{name, name_length} : std::string_view{};
    if (!owner || wanted_name.empty() || !function_out) { return UE4SS_MOD_INVALID_ARGUMENT; }

    UE4SSObjectHandle found = 0;
    engine::for_each_object(MAX_PUBLIC_OBJECTS, [&](int32_t, void* object)
    {
        if (found || !object_matches_name(object, wanted_name)) { return; }
        void* object_class = nullptr;
        void* object_outer = nullptr;
        if (!read_safe(&object_class, reinterpret_cast<uint64_t>(object) + engine::OFF_CLASS_PRIVATE, sizeof(object_class)) ||
            !object_matches_name(object_class, "Function") ||
            !read_safe(&object_outer, reinterpret_cast<uint64_t>(object) + 0x20, sizeof(object_outer)) || object_outer != owner)
        {
            return;
        }
        found = object_handle(object);
    });
    if (!found) { return UE4SS_MOD_NOT_FOUND; }
    *function_out = found;
    return UE4SS_MOD_OK;
}

static auto host_get_object_name(void*, UE4SSObjectHandle handle, char* buffer, uint32_t capacity,
                                 uint32_t* length_out) -> int32_t
{
    void* object = object_from_handle(handle);
    if (!object || !length_out) { return UE4SS_MOD_INVALID_HANDLE; }
    char name[80] = {};
    if (!object_name(object, name, sizeof(name))) { return UE4SS_MOD_ENGINE_FAILURE; }
    const uint32_t length = static_cast<uint32_t>(std::strlen(name));
    *length_out = length;
    if (!buffer || capacity <= length) { return UE4SS_MOD_BUFFER_TOO_SMALL; }
    std::memcpy(buffer, name, length + 1);
    return UE4SS_MOD_OK;
}

static auto related_object(UE4SSObjectHandle handle, uint64_t offset, UE4SSObjectHandle* related_out) -> int32_t
{
    void* object = object_from_handle(handle);
    if (!object || !related_out) { return UE4SS_MOD_INVALID_HANDLE; }
    void* related = nullptr;
    if (!read_safe(&related, reinterpret_cast<uint64_t>(object) + offset, sizeof(related)))
    {
        return UE4SS_MOD_ENGINE_FAILURE;
    }
    if (!related)
    {
        *related_out = 0;
        return UE4SS_MOD_OK;
    }
    *related_out = object_handle(related);
    return *related_out ? UE4SS_MOD_OK : UE4SS_MOD_INVALID_HANDLE;
}

static auto host_get_object_class(void*, UE4SSObjectHandle handle, UE4SSObjectHandle* class_out) -> int32_t
{
    return related_object(handle, engine::OFF_CLASS_PRIVATE, class_out);
}

static auto host_get_object_outer(void*, UE4SSObjectHandle handle, UE4SSObjectHandle* outer_out) -> int32_t
{
    return related_object(handle, 0x20, outer_out);
}

static auto host_invoke_process_event(void*, UE4SSObjectHandle object_handle_value, UE4SSObjectHandle function_handle,
                                      void* parameters, uint32_t) -> int32_t
{
    if (g_process_event_depth == 0) { return UE4SS_MOD_WRONG_THREAD; }
    if (g_process_event_depth >= MAX_PROCESS_EVENT_RECURSION) { return UE4SS_MOD_RECURSION_LIMIT; }
    void* object = object_from_handle(object_handle_value);
    void* function = object_from_handle(function_handle);
    if (!object || !function) { return UE4SS_MOD_INVALID_HANDLE; }
    void* function_class = nullptr;
    if (!read_safe(&function_class, reinterpret_cast<uint64_t>(function) + engine::OFF_CLASS_PRIVATE, sizeof(function_class)) ||
        !object_matches_name(function_class, "Function"))
    {
        return UE4SS_MOD_INVALID_ARGUMENT;
    }
    return call_process_event(object, function, parameters) ? UE4SS_MOD_OK : UE4SS_MOD_ENGINE_FAILURE;
}

static auto host_defer(void*, UE4SSDeferredCallbackV1 callback, void* callback_context) -> int32_t
{
    if (!callback) { return UE4SS_MOD_INVALID_ARGUMENT; }
    std::lock_guard lock{g_deferred_mutex};
    g_deferred_tasks.push_back({callback, callback_context});
    return UE4SS_MOD_QUEUED;
}

static void drain_deferred_tasks()
{
    std::vector<DeferredTask> tasks;
    {
        std::lock_guard lock{g_deferred_mutex};
        tasks.swap(g_deferred_tasks);
    }
    for (const auto& task : tasks) { task.callback(task.context); }
}

static auto controller_from_handle(UE4SSObjectHandle handle) -> void*
{
    auto* controller = object_from_handle(handle);
    void* vtable = nullptr;
    if (!controller || !read_safe(&vtable, reinterpret_cast<uint64_t>(controller), sizeof(vtable)) ||
        reinterpret_cast<uint64_t>(vtable) != g_pal_player_controller_vt_addr + 16)
    {
        return nullptr;
    }
    return controller;
}

static auto is_admin(void* controller) -> bool
{
    uint8_t admin = 0;
    return controller && read_safe(&admin, reinterpret_cast<uint64_t>(controller) + 0x850, 1) && (admin & 1) != 0;
}

static auto api_string(const char* data, uint32_t length) -> std::string_view
{
    return data && length <= 1023 ? std::string_view{data, length} : std::string_view{};
}

static void host_log(void*, uint32_t level, const char* text, uint32_t length)
{
    const char* label = level == UE4SS_MOD_LOG_ERROR ? "error" : level == UE4SS_MOD_LOG_WARNING ? "warning" : "info";
    log_line("[mod:%s] %.*s\n", label, static_cast<int>(length), text ? text : "");
}

static auto host_grant_exp(void*, UE4SSObjectHandle caller_handle,
                           const char* target, uint32_t target_length, int32_t amount) -> int32_t
{
    void* caller = controller_from_handle(caller_handle);
    auto player_name = api_string(target, target_length);
    if (!caller || player_name.empty() || amount <= 0) { return UE4SS_MOD_INVALID_ARGUMENT; }
    if (!is_admin(caller)) { return UE4SS_MOD_PERMISSION_DENIED; }

    void* target_controller = find_player_controller(player_name);
    void* player_character = nullptr;
    if (target_controller)
    {
        read_safe(&player_character, reinterpret_cast<uint64_t>(target_controller) + 0x2d0, sizeof(player_character));
    }
    if (!player_character) { return UE4SS_MOD_NOT_FOUND; }
    if (!g_pal_utility_cdo || !g_fn_get_exp_database || !g_fn_add_party_exp) { return UE4SS_MOD_UNAVAILABLE; }

    struct { void* world_context; void* return_value; } database_params{caller, nullptr};
    call_process_event(g_pal_utility_cdo, g_fn_get_exp_database, &database_params);
    void* exp_database = database_params.return_value;
    void* exp_table = nullptr;
    if (exp_database)
    {
        read_safe(&exp_table, reinterpret_cast<uint64_t>(exp_database) + 0x28, sizeof(exp_table));
    }
    if (!exp_database || !exp_table) { return UE4SS_MOD_ENGINE_FAILURE; }

    struct
    {
        int64_t exp_value;
        void** gift_player_data;
        int32_t gift_player_num;
        int32_t gift_player_max;
        uint8_t call_delegate;
    } params{amount, &player_character, 1, 1, 1};
    call_process_event(exp_database, g_fn_add_party_exp, &params);
    log_line("[poc] added %d EXP to %.*s through PalExpDatabase\n",
             amount, static_cast<int>(player_name.size()), player_name.data());
    return UE4SS_MOD_OK;
}

static auto host_grant_item(void*, UE4SSObjectHandle caller_handle,
                            const char* target, uint32_t target_length,
                            const char* item_id, uint32_t item_id_length, int32_t count,
                            UE4SSPalworldItemGrantResultV1* result) -> int32_t
{
    void* caller = controller_from_handle(caller_handle);
    auto player_name = api_string(target, target_length);
    auto item_name = api_string(item_id, item_id_length);
    if (!caller || player_name.empty() || item_name.empty() || count <= 0) { return UE4SS_MOD_INVALID_ARGUMENT; }
    if (!is_admin(caller)) { return UE4SS_MOD_PERMISSION_DENIED; }
    if (!g_fn_get_pal_player_state || !g_fn_get_inventory_data || !g_fn_add_item_internal || !g_fn_count_item_num)
    {
        return UE4SS_MOD_UNAVAILABLE;
    }

    void* target_controller = find_player_controller(player_name);
    if (!target_controller) { return UE4SS_MOD_NOT_FOUND; }
    uint32_t item_index = 0;
    if (!make_name(item_name, item_index)) { return UE4SS_MOD_INVALID_ARGUMENT; }

    void* player_state = get_pal_player_state(target_controller);
    void* inventory_data = nullptr;
    call_process_event(player_state, g_fn_get_inventory_data, &inventory_data);
    if (!player_state || !inventory_data) { return UE4SS_MOD_ENGINE_FAILURE; }

    struct CountParams { uint32_t item_index; uint32_t item_number; int32_t return_value; };
    CountParams before{item_index, 0, 0}, after{item_index, 0, 0};
    call_process_event(inventory_data, g_fn_count_item_num, &before);
    struct AddParams
    {
        uint32_t item_index;
        uint32_t item_number;
        int32_t count;
        uint8_t assign_passive;
        uint8_t pad0d[3];
        float log_delay;
        uint8_t notify_log;
        uint8_t return_value;
    } params{item_index, 0, count, 0, {}, 0.0f, 1, 0xff};
    call_process_event(inventory_data, g_fn_add_item_internal, &params);
    call_process_event(inventory_data, g_fn_count_item_num, &after);
    if (result && result->struct_size >= sizeof(UE4SSPalworldItemGrantResultV1))
    {
        result->before_count = before.return_value;
        result->after_count = after.return_value;
        result->engine_result = params.return_value;
    }
    log_line("[poc] item result: target=%.*s item=%.*s requested=%d before=%d after=%d result=%u\n",
             static_cast<int>(player_name.size()), player_name.data(),
             static_cast<int>(item_name.size()), item_name.data(), count,
             before.return_value, after.return_value, params.return_value);
    return UE4SS_MOD_OK;
}

static auto host_grant_pal(void*, UE4SSObjectHandle caller_handle,
                           const char* target, uint32_t target_length,
                           const char* pal_id, uint32_t pal_id_length, int32_t level, int32_t count) -> int32_t
{
    void* caller = controller_from_handle(caller_handle);
    auto player_name = api_string(target, target_length);
    auto pal_name = api_string(pal_id, pal_id_length);
    if (!caller || player_name.empty() || pal_name.empty() || level <= 0 || count <= 0 || count > 10)
    {
        return UE4SS_MOD_INVALID_ARGUMENT;
    }
    if (!is_admin(caller)) { return UE4SS_MOD_PERMISSION_DENIED; }
    if (!g_fn_create_otomo_by_name_list) { return UE4SS_MOD_UNAVAILABLE; }

    void* target_controller = find_player_controller(player_name);
    if (!target_controller) { return UE4SS_MOD_NOT_FOUND; }
    uint32_t pal_index = 0;
    if (!make_name(pal_name, pal_index)) { return UE4SS_MOD_INVALID_ARGUMENT; }

    std::vector<PalDebugOtomoInfo> pals(static_cast<size_t>(count));
    for (auto& pal : pals)
    {
        pal.pal_name_index = pal_index;
        pal.level = level;
        pal.rank = 1;
    }
    ArrayParams params{pals.data(), count, count};
    g_pending_pal_grants[target_controller] += count;
    call_process_event(target_controller, g_fn_create_otomo_by_name_list, &params);
    log_line("[poc] queued %.*s Pal %.*s level=%d count=%d\n",
             static_cast<int>(player_name.size()), player_name.data(),
             static_cast<int>(pal_name.size()), pal_name.data(), level, count);
    return UE4SS_MOD_QUEUED;
}

static auto host_teleport(void*, UE4SSObjectHandle caller_handle, float x, float y, float z) -> int32_t
{
    void* caller = controller_from_handle(caller_handle);
    if (!caller) { return UE4SS_MOD_INVALID_ARGUMENT; }
    if (!is_admin(caller)) { return UE4SS_MOD_PERMISSION_DENIED; }
    if (!g_fn_teleport) { return UE4SS_MOD_UNAVAILABLE; }

    void* cheat_manager = nullptr;
    read_safe(&cheat_manager, reinterpret_cast<uint64_t>(caller) + 0x3f8, sizeof(cheat_manager));
    if (!cheat_manager && g_fn_enable_cheats)
    {
        call_process_event(caller, g_fn_enable_cheats, nullptr);
        read_safe(&cheat_manager, reinterpret_cast<uint64_t>(caller) + 0x3f8, sizeof(cheat_manager));
    }
    if (!cheat_manager && g_gameplay_statics_cdo && g_fn_spawn_object)
    {
        void* cheat_class = nullptr;
        read_safe(&cheat_class, reinterpret_cast<uint64_t>(caller) + 0x400, sizeof(cheat_class));
        struct { void* object_class; void* outer; void* return_value; } params{cheat_class, caller, nullptr};
        call_process_event(g_gameplay_statics_cdo, g_fn_spawn_object, &params);
        cheat_manager = params.return_value;
        if (cheat_manager)
        {
            std::memcpy(reinterpret_cast<uint8_t*>(caller) + 0x3f8, &cheat_manager, sizeof(cheat_manager));
            call_process_event(cheat_manager, g_fn_receive_init_cheat_manager, nullptr);
        }
    }
    if (!cheat_manager) { return UE4SS_MOD_ENGINE_FAILURE; }

    std::array<float, 3> params{x, y, z};
    call_process_event(cheat_manager, g_fn_teleport, params.data());
    log_line("[poc] teleported to %.2f %.2f %.2f\n", x, y, z);
    return UE4SS_MOD_OK;
}

static auto palworld_subscribe_chat(void*, UE4SSPalworldChatCallbackV1 callback, void* callback_context) -> int32_t
{
    if (!callback) { return UE4SS_MOD_INVALID_ARGUMENT; }
    std::lock_guard lock{g_chat_subscribers_mutex};
    g_chat_subscribers.push_back({callback, callback_context});
    return UE4SS_MOD_OK;
}

static auto dispatch_palworld_chat(UE4SSObjectHandle sender, uint32_t sender_flags, std::string_view message) -> bool
{
    std::vector<PalworldChatSubscriber> subscribers;
    {
        std::lock_guard lock{g_chat_subscribers_mutex};
        subscribers = g_chat_subscribers;
    }
    const UE4SSPalworldChatEventV1 event{
        .struct_size = sizeof(UE4SSPalworldChatEventV1),
        .sender_flags = sender_flags,
        .sender = sender,
        .message = {message.data(), static_cast<uint32_t>(message.size()), 0},
    };
    for (const auto& subscriber : subscribers)
    {
        if (subscriber.callback(subscriber.context, &event) == UE4SS_PALWORLD_CHAT_CONSUME) { return true; }
    }
    return false;
}

static const UE4SSPalworldExtensionV1 g_palworld_extension{
    .api_version = UE4SS_PALWORLD_EXTENSION_API_VERSION,
    .struct_size = sizeof(UE4SSPalworldExtensionV1),
    .extension_context = nullptr,
    .subscribe_chat = &palworld_subscribe_chat,
    .grant_exp = &host_grant_exp,
    .grant_item = &host_grant_item,
    .grant_pal = &host_grant_pal,
    .teleport = &host_teleport,
};

static auto host_get_extension(void*, const char* extension_id, uint32_t extension_id_length,
                               uint32_t extension_api_version, const void** extension_out) -> int32_t
{
    if (!extension_id || !extension_out) { return UE4SS_MOD_INVALID_ARGUMENT; }
    const std::string_view id{extension_id, extension_id_length};
    if (id != UE4SS_PALWORLD_EXTENSION_ID || extension_api_version != UE4SS_PALWORLD_EXTENSION_API_VERSION)
    {
        return UE4SS_MOD_NOT_FOUND;
    }
    *extension_out = &g_palworld_extension;
    return UE4SS_MOD_OK;
}

static void finish_pending_pal_grant(void* player_controller, void* callback_params)
{
    auto pending = g_pending_pal_grants.find(player_controller);
    if (pending == g_pending_pal_grants.end()) { return; }
    if (!g_pal_utility_cdo || !g_fn_get_character_manager || !g_fn_get_individual_handle ||
        !g_fn_get_component_by_class || !g_otomo_holder_class || !g_fn_add_otomo_to_free_slot)
    {
        log_line("[poc] Pal placement unavailable: utility=%p manager_fn=%p handle_fn=%p component_fn=%p holder_class=%p add_fn=%p\n",
                 g_pal_utility_cdo, g_fn_get_character_manager, g_fn_get_individual_handle,
                 g_fn_get_component_by_class, g_otomo_holder_class, g_fn_add_otomo_to_free_slot);
        g_pending_pal_grants.erase(pending);
        return;
    }

    struct { void* world_context; void* return_value; } manager_params{player_controller, nullptr};
    call_process_event(g_pal_utility_cdo, g_fn_get_character_manager, &manager_params);
    struct
    {
        uint8_t instance_id[0x30];
        void* return_value;
    } handle_params{};
    std::memcpy(handle_params.instance_id, callback_params, sizeof(handle_params.instance_id));
    call_process_event(manager_params.return_value, g_fn_get_individual_handle, &handle_params);

    struct { void* component_class; void* return_value; } holder_params{g_otomo_holder_class, nullptr};
    call_process_event(player_controller, g_fn_get_component_by_class, &holder_params);
    struct { void* handle; uint8_t return_value; } add_params{handle_params.return_value, 0};
    call_process_event(holder_params.return_value, g_fn_add_otomo_to_free_slot, &add_params);
    log_line("[poc] Pal placement result: manager=%p handle=%p holder=%p added=%u\n",
             manager_params.return_value, handle_params.return_value, holder_params.return_value,
             add_params.return_value);

    if (--pending->second <= 0)
    {
        g_pending_pal_grants.erase(pending);
    }
}

struct HookEntry
{
    uint64_t vtable_addr;
    engine::processevent_t orig;
    const char* name;
};
static HookEntry g_hooks[4];
static int g_hook_count = 0;

struct ProcessEventDepthGuard
{
    ProcessEventDepthGuard() { ++g_process_event_depth; }
    ~ProcessEventDepthGuard() { --g_process_event_depth; }
};

static void hook_processevent(void* self, void* function, void* parms)
{
    engine::processevent_t orig = g_hooks[0].orig;
    uint64_t self_vt = reinterpret_cast<uint64_t>(engine::vtable_of(self));
    for (int i = 0; i < g_hook_count; ++i)
    {
        if (self_vt == g_hooks[i].vtable_addr + 16)
        {
            orig = g_hooks[i].orig;
            break;
        }
    }
    if (!orig) { return; }
    ProcessEventDepthGuard depth_guard;
    if (g_process_event_depth > MAX_PROCESS_EVENT_RECURSION)
    {
        orig(self, function, parms);
        return;
    }
    if (g_process_event_depth == 1) { drain_deferred_tasks(); }

    const uint64_t call_id = g_process_event_call_id.fetch_add(1, std::memory_order_relaxed);
    UE4SSProcessEventV1 mod_event{
        .struct_size = sizeof(UE4SSProcessEventV1),
        .phase = UE4SS_PROCESS_EVENT_PRE,
        .flags = 0,
        .recursion_depth = g_process_event_depth,
        .call_id = call_id,
        .object = object_handle(self),
        .function = object_handle(function),
        .parameters = parms,
        .parameters_size = 0,
        .reserved = 0,
    };
    g_mod_loader.dispatch_process_event(mod_event);

    uint32_t flags = 0;
    read_safe(&flags, reinterpret_cast<uint64_t>(function) + 0xb0, 4);
    bool is_server_rpc = (flags & 0x200000) != 0;
    bool seen = !g_seen_functions.insert(function).second;
    bool finish_pal_grant = function == g_fn_created_otomo_callback && g_pending_pal_grants.contains(self);
    char namebuf[80] = {};
    bool has_name = fname_str(reinterpret_cast<uint64_t>(function), namebuf, sizeof(namebuf));
    bool is_nickname_event = has_name && std::strcmp(namebuf, "NotifyNickNameUpdated_ToClient") == 0;
    bool is_chat_event = has_name && std::strcmp(namebuf, "EnterChat_Receive") == 0;
    bool should_log = !seen || is_server_rpc;
    char strbuf[300] = {};
    bool has_str = false;
    if (should_log || is_nickname_event || is_chat_event)
    {
        for (int off = 0; off <= 0x60 && !has_str; off += 8)
        {
            has_str = try_read_fstring(reinterpret_cast<uint8_t*>(parms) + off, strbuf, sizeof(strbuf));
        }
    }
    if (should_log)
    {
        log_line("[hook] fn=%p %s flags=%08x%s%s%s\n", function,
                 has_name ? namebuf : "?", flags,
                 is_server_rpc ? " SRV-RPC" : "", has_str ? " STRING=\"" : "", has_str ? strbuf : "");
        if (has_str) { log_line("[hook]   ^^ \"%s\"\n", strbuf); }
    }
    if (is_nickname_event && has_str)
    {
        g_player_names[self] = strbuf;
        log_line("[poc] registered player %s controller=%p\n", strbuf, self);
    }
    if (is_chat_event && has_str)
    {
        const uint32_t sender_flags = is_admin(self) ? UE4SS_PALWORLD_SENDER_ADMIN : 0;
        if (dispatch_palworld_chat(object_handle(self), sender_flags, strbuf))
        {
            mod_event.phase = UE4SS_PROCESS_EVENT_POST;
            mod_event.flags = UE4SS_PROCESS_EVENT_ORIGINAL_SKIPPED;
            g_mod_loader.dispatch_process_event(mod_event, true);
            return;
        }
    }
    orig(self, function, parms);
    if (finish_pal_grant)
    {
        finish_pending_pal_grant(self, parms);
    }
    mod_event.phase = UE4SS_PROCESS_EVENT_POST;
    g_mod_loader.dispatch_process_event(mod_event, true);
}

static auto fully_mapped(uint64_t addr, uint64_t size) -> bool
{
    uint64_t end = g_maps.range_end(addr);
    return end != 0 && addr + size <= end;
}

static auto vtable_ok(void* obj) -> bool
{
    auto addr = reinterpret_cast<uint64_t>(obj);
    if (addr < 0x1000 || (addr & 0x7)) { return false; }
    if (!fully_mapped(addr, 8)) { return false; }
    auto vt = *reinterpret_cast<uint64_t*>(addr);
    return vt >= 0x1400000 && vt < 0x2600000;
}

static auto score_candidate(uint64_t ptr) -> int32_t
{
    if (!fully_mapped(ptr, 64 * 8)) { return 0; }
    auto** chunks = reinterpret_cast<void**>(ptr);
    int32_t score = 0;
    for (int c = 0; c < 64; ++c)
    {
        auto chunk = reinterpret_cast<uint64_t>(chunks[c]);
        if (chunk < 0x10000 || !fully_mapped(chunk, 0x180))
        {
            if (c == 0) { return 0; }
            break;
        }
        auto* items = reinterpret_cast<engine::FUObjectItem*>(chunk);
        for (int i = 0; i < 16; ++i)
        {
            void* obj = items[i].object;
            if (!obj || !vtable_ok(obj)) { continue; }
            auto obj_addr = reinterpret_cast<uint64_t>(obj);
            if (!fully_mapped(obj_addr + 0xC, 4)) { continue; }
            int32_t expected = c * engine::ELEMENTS_PER_CHUNK + i;
            if (*reinterpret_cast<int32_t*>(obj_addr + 0xC) == expected)
            {
                score += 10;
            }
        }
    }
    return score;
}

static auto scan_bss_best() -> uint64_t
{
    g_maps.load(true);
    struct sigaction sa{};
    sa.sa_sigaction = fault_handler;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);
    uint64_t best_addr = 0;
    int32_t best_score = 0;
    for (auto [start, end] : g_maps.ranges())
    {
        if (!(start <= 0xc11e878 && end > 0xc11e878)) { continue; }
        g_fault_guard = 1;
        if (sigsetjmp(g_fault_jmp, 1) != 0)
        {
            g_fault_guard = 0;
            break;
        }
        for (uint64_t addr = start; addr + 8 <= end; addr += 8)
        {
            auto val = *reinterpret_cast<uint64_t*>(addr);
            if (val < 0x10000 || val > 0x7fffffffffff) { continue; }
            int32_t score = score_candidate(val);
            if (score > best_score)
            {
                best_score = score;
                best_addr = addr;
            }
        }
        g_fault_guard = 0;
    }
    log_line("[poc] scan best: @%p score=%d\n", reinterpret_cast<void*>(best_addr), best_score);
    return best_score >= 100 ? best_addr : 0;
}

static auto wait_for_engine() -> bool
{
    uint64_t candidate = 0;
    for (int i = 0; i < 60; ++i)
    {
        uint64_t found = scan_bss_best();
        if (found && found == candidate)
        {
            log_line("[poc] stable objarray chunks field @%p\n", reinterpret_cast<void*>(found));
            engine::chunks_field() = found;
            return true;
        }
        candidate = found;
        std::this_thread::sleep_for(std::chrono::seconds(3));
    }
    return false;
}

static auto validate_array() -> bool
{
    int32_t found = 0;
    for (int32_t i = 0; i < 6000 && found < 5; ++i)
    {
        void* obj = engine::get_object(i);
        if (!obj) { continue; }
        void* vt = engine::vtable_of(obj);
        auto addr = reinterpret_cast<uint64_t>(vt);
        if (addr < 0x10000 || addr > 0x7fffffffffff) { continue; }
        const std::string* name = g_namer.lookup(vt);
        log_line("[poc] obj[%d]=%p vt=%p (want %p) vtable=%s\n", i, obj, vt,
                 reinterpret_cast<void*>(g_uclass_vt_addr), name ? demangle(name->c_str()).c_str() : "unknown");
        ++found;
    }
    return found > 0;
}

static void enumerate_classes()
{
    int32_t uclass_count = 0;
    int32_t pal_count = 0;
    engine::for_each_object(500000, [&](int32_t, void* obj)
    {
        uint64_t vt = reinterpret_cast<uint64_t>(engine::vtable_of(obj));
        if (vt != g_uclass_vt_addr + 16) { return; }
        ++uclass_count;
        void* cdo = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(obj) + engine::OFF_UCLASS_CDO);
        if (!cdo) { return; }
        const std::string* name = g_namer.lookup(engine::vtable_of(cdo));
        if (name && name->find("Pal") != std::string::npos)
        {
            if (++pal_count <= 40)
            {
                log_line("[poc] class: %s\n", demangle(name->c_str()).c_str());
            }
        }
    });
    log_line("[poc] uclass_count=%d pal_classes=%d\n", uclass_count, pal_count);
}

static void poc_thread()
{
    std::this_thread::sleep_for(std::chrono::seconds(3));

    char exe_path[512] = {};
    ssize_t len = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
    if (len <= 0) { return; }
    log_line("[poc] injected into: %s\n", exe_path);
    const char* base = std::strrchr(exe_path, '/');
    base = base ? base + 1 : exe_path;
    if (std::strncmp(base, "PalServer-Linux", 15) != 0)
    {
        log_line("[poc] not palserver main binary, idling\n");
        return;
    }

    char log_name[64];
    std::snprintf(log_name, sizeof(log_name), "UE4SS_%d.log", getpid());
    g_log = std::fopen(log_name, "w");

    SymbolTable table;
    if (!SymbolTable::from_file(exe_path, table))
    {
        log_line("[poc] failed to parse dynsym\n");
        return;
    }
    const auto* build = RC::Palworld::find_build(table.build_id, table.file_size);
    if (!build)
    {
        log_line("[UE4SS] unsupported PalServer build: build-id=%s size=%lu; refusing build-specific initialization\n",
                 table.build_id.empty() ? "unavailable" : table.build_id.c_str(),
                 static_cast<unsigned long>(table.file_size));
        return;
    }
    log_line("[UE4SS] recognized PalServer %.*s: build-id=%s size=%lu\n",
             static_cast<int>(build->game_version.size()), build->game_version.data(),
             table.build_id.c_str(), static_cast<unsigned long>(table.file_size));
    log_line("[poc] resolved %zu dynamic symbols\n", table.symbols.size());
    g_namer.build(table);

    g_uclass_vt_addr = table.find("_ZTV6UClass");
    uint64_t pal_pc_vt = table.find("_ZTV20APalPlayerController");
    g_pal_player_controller_vt_addr = pal_pc_vt;
    uint64_t uobject_vt = table.find("_ZTV7UObject");
    log_line("[poc] UClass vt=%p APalPlayerController vt=%p UObject vt=%p\n",
             reinterpret_cast<void*>(g_uclass_vt_addr),
             reinterpret_cast<void*>(pal_pc_vt),
             reinterpret_cast<void*>(uobject_vt));

    log_line("[poc] waiting for engine...\n");
    if (!wait_for_engine())
    {
        log_line("[poc] engine wait timed out\n");
        return;
    }
    log_line("[poc] engine up, validating GUObjectArray\n");
    if (!validate_array())
    {
        log_line("[poc] GUObjectArray validation failed\n");
        return;
    }

    if (!init_name_pool())
    {
        log_line("[poc] FNamePool not found\n");
    }
    else
    {
        char probe[80];
        int ok = 0;
        engine::for_each_object(200, [&](int32_t, void* obj)
        {
            if (ok < 10 && fname_str(reinterpret_cast<uint64_t>(obj), probe, sizeof(probe)))
            {
                const std::string* cls = g_namer.lookup(engine::vtable_of(obj));
                log_line("[poc] name test: %-40s class=%s\n", probe, cls ? demangle(cls->c_str()).c_str() : "?");
                ++ok;
            }
        });
    }

    enumerate_classes();
    resolve_admin_functions();

    static const UE4SSLinuxHostV2 host_api{
        .api_version = UE4SS_LINUX_MOD_API_VERSION,
        .struct_size = sizeof(UE4SSLinuxHostV2),
        .host_context = nullptr,
        .log = &host_log,
        .find_loaded_object = &host_find_loaded_object,
        .find_function = &host_find_function,
        .get_object_name = &host_get_object_name,
        .get_object_class = &host_get_object_class,
        .get_object_outer = &host_get_object_outer,
        .invoke_process_event = &host_invoke_process_event,
        .defer = &host_defer,
        .get_extension = &host_get_extension,
    };
    g_mod_loader.load(std::filesystem::current_path() / "Mods", host_api);

    struct { const char* sym; const char* name; } hook_targets[] = {
        {"_ZTV20APalPlayerController", "APalPlayerController"},
        {"_ZTV15APalPlayerState", "APalPlayerState"},
    };
    for (const auto& t : hook_targets)
    {
        uint64_t vt = table.find(t.sym);
        engine::processevent_t orig = nullptr;
        if (vt && engine::hook_vtable_slot(reinterpret_cast<void*>(vt), engine::PROCESSEVENT_VTABLE_SLOT,
                                           reinterpret_cast<void*>(&hook_processevent), orig))
        {
            g_hooks[g_hook_count++] = {vt, orig, t.name};
            log_line("[poc] hooked %s::ProcessEvent (orig=%p)\n", t.name, reinterpret_cast<void*>(orig));
        }
        else
        {
            log_line("[poc] hook install failed for %s\n", t.name);
        }
    }

    log_line("[poc] done init\n");
}

__attribute__((constructor))
static void ue4ss_init()
{
    std::thread(poc_thread).detach();
}
