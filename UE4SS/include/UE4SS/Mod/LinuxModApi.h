#pragma once

#include <stdint.h>

#define UE4SS_LINUX_MOD_API_VERSION 2u
#define UE4SS_LINUX_MOD_INIT_SYMBOL "ue4ss_mod_init_v2"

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
    UE4SS_MOD_NOT_FOUND = -3,
    UE4SS_MOD_UNAVAILABLE = -4,
    UE4SS_MOD_ENGINE_FAILURE = -5,
    UE4SS_MOD_INVALID_HANDLE = -6,
    UE4SS_MOD_AMBIGUOUS = -7,
    UE4SS_MOD_BUFFER_TOO_SMALL = -8,
    UE4SS_MOD_WRONG_THREAD = -9,
    UE4SS_MOD_RECURSION_LIMIT = -10,
};

enum UE4SSLinuxModLogLevel
{
    UE4SS_MOD_LOG_INFO = 0,
    UE4SS_MOD_LOG_WARNING = 1,
    UE4SS_MOD_LOG_ERROR = 2,
};

enum UE4SSProcessEventPhase
{
    UE4SS_PROCESS_EVENT_PRE = 1,
    UE4SS_PROCESS_EVENT_POST = 2,
};

enum UE4SSProcessEventFlags
{
    UE4SS_PROCESS_EVENT_ORIGINAL_SKIPPED = 1u << 0,
};

typedef uint64_t UE4SSObjectHandle;

typedef struct UE4SSUtf8ViewV1
{
    const char* data;
    uint32_t length;
    uint32_t reserved;
} UE4SSUtf8ViewV1;

typedef struct UE4SSLoadedObjectQueryV1
{
    uint32_t struct_size;
    uint32_t reserved;
    UE4SSUtf8ViewV1 object_name;
    UE4SSUtf8ViewV1 outer_name;
    UE4SSUtf8ViewV1 class_name;
} UE4SSLoadedObjectQueryV1;

typedef struct UE4SSProcessEventV1
{
    uint32_t struct_size;
    uint32_t phase;
    uint32_t flags;
    uint32_t recursion_depth;
    uint64_t call_id;
    UE4SSObjectHandle object;
    UE4SSObjectHandle function;
    void* parameters;
    uint32_t parameters_size;
    uint32_t reserved;
} UE4SSProcessEventV1;

/* Views and ProcessEvent parameter blocks are borrowed for the callback duration. */
typedef void (*UE4SSDeferredCallbackV1)(void* callback_context);
typedef void (*UE4SSProcessEventCallbackV1)(void* mod_context, const UE4SSProcessEventV1* event);

typedef struct UE4SSLinuxHostV2
{
    uint32_t api_version;
    uint32_t struct_size;
    void* host_context;

    void (*log)(void* host_context, uint32_t level, const char* text, uint32_t text_length);
    int32_t (*find_loaded_object)(void* host_context, const UE4SSLoadedObjectQueryV1* query,
                                  UE4SSObjectHandle* object_out);
    int32_t (*find_function)(void* host_context, UE4SSObjectHandle owner,
                             const char* name, uint32_t name_length, UE4SSObjectHandle* function_out);
    int32_t (*get_object_name)(void* host_context, UE4SSObjectHandle object,
                               char* buffer, uint32_t capacity, uint32_t* length_out);
    int32_t (*get_object_class)(void* host_context, UE4SSObjectHandle object, UE4SSObjectHandle* class_out);
    int32_t (*get_object_outer)(void* host_context, UE4SSObjectHandle object, UE4SSObjectHandle* outer_out);
    int32_t (*invoke_process_event)(void* host_context, UE4SSObjectHandle object,
                                    UE4SSObjectHandle function, void* parameters, uint32_t parameters_size);
    int32_t (*defer)(void* host_context, UE4SSDeferredCallbackV1 callback, void* callback_context);
    int32_t (*get_extension)(void* host_context, const char* extension_id, uint32_t extension_id_length,
                             uint32_t extension_api_version, const void** extension_out);
} UE4SSLinuxHostV2;

typedef struct UE4SSLinuxModV2
{
    uint32_t api_version;
    uint32_t struct_size;
    void* mod_context;
    UE4SSProcessEventCallbackV1 on_process_event;
    void (*shutdown)(void* mod_context);
} UE4SSLinuxModV2;

typedef int32_t (*UE4SSLinuxModInitV2)(const UE4SSLinuxHostV2* host, UE4SSLinuxModV2* mod);

/* Source-level aliases for the current ABI. Exported entry points remain versioned. */
typedef UE4SSLinuxHostV2 UE4SSLinuxHost;
typedef UE4SSLinuxModV2 UE4SSLinuxMod;
typedef UE4SSLinuxModInitV2 UE4SSLinuxModInit;
