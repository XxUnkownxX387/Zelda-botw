#ifndef TRANSLATE_CAPI_H
#define TRANSLATE_CAPI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Opaque handle for the translator context
typedef struct translate_context_t translate_context_t;

// Result of a translation operation
typedef struct {
    uint32_t* words;        // SPIR-V words (32-bit), owned by caller, must be freed with translate_free_words
    size_t word_count;      // Number of 32-bit words in the SPIR-V
    int error;              // 0 = success, negative = error code
} translate_result_t;

// Error codes
#define TRANSLATE_OK                    0
#define TRANSLATE_ERR_INVALID_INPUT    -1
#define TRANSLATE_ERR_PARSE_FAILED     -2
#define TRANSLATE_ERR_COMPILE_FAILED   -3
#define TRANSLATE_ERR_OOM              -4
#define TRANSLATE_ERR_UNKNOWN          -5

// Initialize the translator context (loads Lossless.dll, extracts and caches shaders)
// Returns a context handle, or NULL on failure.
// dll_path: path to Lossless.dll (must be valid for the lifetime of the context)
translate_context_t* translate_init(const char* dll_path);

// Free the translator context and all cached resources
void translate_fini(translate_context_t* ctx);

// Translate a single DXBC shader to SPIR-V
// ctx: translator context (must be valid)
// dxbc_data: pointer to DXBC bytecode
// dxbc_size: size of DXBC bytecode in bytes
// Returns: translate_result_t with SPIR-V words (caller owns the words buffer)
translate_result_t translate_dxbc_to_spirv(translate_context_t* ctx, const uint8_t* dxbc_data, size_t dxbc_size);

// Free SPIR-V words returned by translate_dxbc_to_spirv
void translate_free_words(uint32_t* words);

// Get the last error message from the context (valid until next call)
const char* translate_get_error(translate_context_t* ctx);

#ifdef __cplusplus
}
#endif

#endif // TRANSLATE_CAPI_H
