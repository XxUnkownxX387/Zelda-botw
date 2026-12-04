#ifndef TRANSLATE_CAPI_H
#define TRANSLATE_CAPI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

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

// One-shot translation without persistent context (for lsfg_dll_load)
translate_result_t translate_dxbc_to_spirv(const uint8_t* dxbc_data, size_t dxbc_size);
void translate_free_words(uint32_t* words);
const char* translate_get_last_error(void);

#ifdef __cplusplus
}
#endif

#endif // TRANSLATE_CAPI_H
