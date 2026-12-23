/* Offline adapter example. Copying input exercises the interface without
 * requiring a model, network, or external service. */
#include "muos.h"
#include "muos_ai.h"

static muos_ai_status_t echo(void* unused, const muos_ai_request_t* request,
                             muos_ai_response_t* response) {
    (void)unused;
    if (request->prompt.length > response->capacity) return MUOS_AI_EOVERFLOW;
    for (unsigned i=0; i<request->prompt.length; ++i)
        response->data[i] = request->prompt.data[i];
    response->length = request->prompt.length;
    return MUOS_AI_OK;
}

int main(int argc, char** argv) {
    const muos_ai_provider_v1_t provider = {
        MUOS_AI_ABI_V1, sizeof(muos_ai_provider_v1_t), "echo", 0, echo
    };
    const char* s = argc > 1 ? argv[1] : "MuOS";
    const muos_ai_request_t request = {
        MUOS_AI_ABI_V1, 0, {s, muos_strlen(s)}, {0, 0}
    };
    char buf[256];
    muos_ai_response_t output = {buf, sizeof(buf), 0};
    if (muos_ai_complete(&provider, &request, &output) != MUOS_AI_OK) return 1;
    muos_write(1, output.data, output.length);
    muos_puts("\n");
    return 0;
}
