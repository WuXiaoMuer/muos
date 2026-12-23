#ifndef MUOS_AI_H
#define MUOS_AI_H

/* Provider-neutral application interface for future MuOS integrations.
 * This header declares a contract only. MuOS does not currently ship a
 * provider, transport, or model runtime. */

typedef unsigned int muos_ai_u32;

#define MUOS_AI_ABI_V1           1u
#define MUOS_AI_MAX_INPUT_BYTES  65536u
#define MUOS_AI_MAX_OUTPUT_BYTES 65536u

typedef enum {
    MUOS_AI_OK = 0,
    MUOS_AI_EINVAL = -1,
    MUOS_AI_ENOSYS = -2,
    MUOS_AI_EIO = -3,
    MUOS_AI_EQUOTA = -4,
    MUOS_AI_ECANCELLED = -5,
    MUOS_AI_EOVERFLOW = -6
} muos_ai_status_t;

typedef struct {
    const char *data;
    muos_ai_u32 length;
} muos_ai_slice_t;

typedef struct {
    muos_ai_u32 abi_version;
    muos_ai_u32 flags;
    muos_ai_slice_t prompt;
    muos_ai_slice_t context;
} muos_ai_request_t;

typedef struct {
    char *data;
    muos_ai_u32 capacity;
    muos_ai_u32 length;
} muos_ai_response_t;

/* A provider writes no more than response->capacity bytes and sets length
 * to the number of bytes written. The result is not implicitly NUL-terminated.
 * `userdata` is owned by the provider and is never interpreted by MuOS. */
typedef muos_ai_status_t (*muos_ai_complete_fn)(
    void *userdata,
    const muos_ai_request_t *request,
    muos_ai_response_t *response);

typedef struct {
    muos_ai_u32 abi_version;
    muos_ai_u32 struct_size;
    const char *name;
    void *userdata;
    muos_ai_complete_fn complete;
} muos_ai_provider_v1_t;

#endif
