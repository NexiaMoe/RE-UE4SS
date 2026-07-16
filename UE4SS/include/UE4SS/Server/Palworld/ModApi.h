#pragma once

#include <stdint.h>

#include <UE4SS/Mod/LinuxModApi.h>

#define UE4SS_PALWORLD_EXTENSION_ID "ue4ss.palworld"
#define UE4SS_PALWORLD_EXTENSION_API_VERSION 1u

enum UE4SSPalworldChatResult
{
    UE4SS_PALWORLD_CHAT_PASS = 0,
    UE4SS_PALWORLD_CHAT_CONSUME = 1,
};

enum UE4SSPalworldSenderFlags
{
    UE4SS_PALWORLD_SENDER_ADMIN = 1u << 0,
};

typedef struct UE4SSPalworldItemGrantResultV1
{
    uint32_t struct_size;
    int32_t before_count;
    int32_t after_count;
    uint32_t engine_result;
} UE4SSPalworldItemGrantResultV1;

typedef struct UE4SSPalworldChatEventV1
{
    uint32_t struct_size;
    uint32_t sender_flags;
    UE4SSObjectHandle sender;
    UE4SSUtf8ViewV1 message;
} UE4SSPalworldChatEventV1;

typedef uint32_t (*UE4SSPalworldChatCallbackV1)(void* callback_context, const UE4SSPalworldChatEventV1* event);

typedef struct UE4SSPalworldExtensionV1
{
    uint32_t api_version;
    uint32_t struct_size;
    void* extension_context;

    int32_t (*subscribe_chat)(void* extension_context, UE4SSPalworldChatCallbackV1 callback, void* callback_context);
    int32_t (*grant_exp)(void* extension_context, UE4SSObjectHandle caller,
                         const char* target, uint32_t target_length, int32_t amount);
    int32_t (*grant_item)(void* extension_context, UE4SSObjectHandle caller,
                          const char* target, uint32_t target_length,
                          const char* item_id, uint32_t item_id_length, int32_t count,
                          UE4SSPalworldItemGrantResultV1* result);
    int32_t (*grant_pal)(void* extension_context, UE4SSObjectHandle caller,
                         const char* target, uint32_t target_length,
                         const char* pal_id, uint32_t pal_id_length, int32_t level, int32_t count);
    int32_t (*teleport)(void* extension_context, UE4SSObjectHandle caller, float x, float y, float z);
} UE4SSPalworldExtensionV1;
