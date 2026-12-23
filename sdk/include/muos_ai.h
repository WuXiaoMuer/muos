#ifndef MUOS_AI_H
#define MUOS_AI_H

/* Synchronous provider API for MuOS applications. The caller binds a
 * trusted adapter inside its own process. No implicit transport. */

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

/* Providers are local code. Validation guards the ABI contract but cannot
 * sandbox a callback that writes outside its own buffers. */
static inline muos_ai_status_t muos_ai_complete(
    const muos_ai_provider_v1_t *provider,
    const muos_ai_request_t *request,
    muos_ai_response_t *response) {
    if (!response) return MUOS_AI_EINVAL;
    response->length = 0;
    if (!request || request->abi_version != MUOS_AI_ABI_V1 || request->flags ||
        !request->prompt.data || !request->prompt.length ||
        (request->context.length && !request->context.data) ||
        !response->data || !response->capacity) return MUOS_AI_EINVAL;

    if (request->prompt.length > MUOS_AI_MAX_INPUT_BYTES ||
        request->context.length > MUOS_AI_MAX_INPUT_BYTES - request->prompt.length ||
        response->capacity > MUOS_AI_MAX_OUTPUT_BYTES) return MUOS_AI_EOVERFLOW;

    if (!provider) return MUOS_AI_ENOSYS;
    if (provider->abi_version != MUOS_AI_ABI_V1 ||
        provider->struct_size < sizeof(*provider)) return MUOS_AI_EINVAL;
    if (!provider->complete) return MUOS_AI_ENOSYS;

    muos_ai_response_t output = *response;
    muos_ai_status_t status = provider->complete(provider->userdata, request, &output);
    if (status != MUOS_AI_OK) return status;
    if (output.data != response->data || output.capacity != response->capacity)
        return MUOS_AI_EIO;
    if (output.length > response->capacity) return MUOS_AI_EOVERFLOW;
    response->length = output.length;
    return MUOS_AI_OK;
}

#endif
