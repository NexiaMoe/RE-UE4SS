#pragma once

#include <stdint.h>

#define UE4SS_LINUX_MOD_API_VERSION 1u
#define UE4SS_LINUX_MOD_INIT_SYMBOL "ue4ss_mod_init_v1"

#ifdef __cplusplus
#define UE4SS_LINUX_MOD_EXTERN extern "C"
#else
#define UE4SS_LINUX_MOD_EXTERN extern
#endif

#if defined(__GNUC__) || defined(__clang__)
#define UE4SS_LINUX_MOD_EXPORT UE4SS_LINUX_MOD_EXTERN __attribute__((visibility("default")))
#else
#define UE4SS_LINUX_MOD_EXPORT UE4SS_LINUX_MOD_EXTERN
#endif

enum UE4SSLinuxModStatus
{
    UE4SS_MOD_OK = 0,
    UE4SS_MOD_QUEUED = 1,
    UE4SS_MOD_INVALID_ARGUMENT = -1,
    UE4SS_MOD_PERMISSION_DENIED = -2,
    UE4SS_MOD_TARGET_NOT_FOUND = -3,
    UE4SS_MOD_UNAVAILABLE = -4,
    UE4SS_MOD_ENGINE_FAILURE = -5,
};

enum UE4SSLinuxModLogLevel
{
    UE4SS_MOD_LOG_INFO = 0,
    UE4SS_MOD_LOG_WARNING = 1,
    UE4SS_MOD_LOG_ERROR = 2,
};

enum UE4SSLinuxModChatResult
{
    UE4SS_MOD_CHAT_PASS = 0,
    UE4SS_MOD_CHAT_CONSUME = 1,
};

enum UE4SSLinuxModSenderFlags
{
    UE4SS_MOD_SENDER_ADMIN = 1u << 0,
};

typedef uint64_t UE4SSControllerHandle;

typedef struct UE4SSItemGrantResultV1
{
    uint32_t struct_size;
    int32_t before_count;
    int32_t after_count;
    uint32_t engine_result;
} UE4SSItemGrantResultV1;

typedef struct UE4SSChatEventV1
{
    uint32_t struct_size;
    uint32_t sender_flags;
    UE4SSControllerHandle sender;
    const char* message;
    uint32_t message_length;
} UE4SSChatEventV1;

typedef struct UE4SSLinuxHostV1
{
    uint32_t api_version;
    uint32_t struct_size;
    void* host_context;

    void (*log)(void* host_context, uint32_t level, const char* text, uint32_t text_length);
    int32_t (*grant_exp)(void* host_context, UE4SSControllerHandle caller,
                         const char* target, uint32_t target_length, int32_t amount);
    int32_t (*grant_item)(void* host_context, UE4SSControllerHandle caller,
                          const char* target, uint32_t target_length,
                          const char* item_id, uint32_t item_id_length, int32_t count,
                          UE4SSItemGrantResultV1* result);
    int32_t (*grant_pal)(void* host_context, UE4SSControllerHandle caller,
                         const char* target, uint32_t target_length,
                         const char* pal_id, uint32_t pal_id_length, int32_t level, int32_t count);
    int32_t (*teleport)(void* host_context, UE4SSControllerHandle caller, float x, float y, float z);
} UE4SSLinuxHostV1;

typedef struct UE4SSLinuxModV1
{
    uint32_t api_version;
    uint32_t struct_size;
    void* mod_context;
    uint32_t (*on_chat)(void* mod_context, const UE4SSChatEventV1* event);
    void (*shutdown)(void* mod_context);
} UE4SSLinuxModV1;

typedef int32_t (*UE4SSLinuxModInitV1)(const UE4SSLinuxHostV1* host, UE4SSLinuxModV1* mod);
