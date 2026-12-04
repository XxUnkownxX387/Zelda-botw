#include "translate_capi.h"
#include <vector>
#include <string>
#include <mutex>
#include <unordered_map>
#include <cstring>
#include <cstdlib>

// Forward declarations for the BloodFrame translation code
namespace Extract {
    void setDllPath(const std::string& path);
    void extractShaders();
    std::vector<uint8_t> getShader(const std::string& name);
    std::vector<uint8_t> translateShader(std::vector<uint8_t> bytecode);
}

static std::mutex g_translate_mutex;
static std::string g_last_error;

static void set_last_error(const char* msg) {
    if (msg) g_last_error = msg;
    else g_last_error.clear();
}

extern "C" {

translate_result_t translate_dxbc_to_spirv(const uint8_t* dxbc_data, size_t dxbc_size) {
    translate_result_t result = {nullptr, 0, TRANSLATE_ERR_UNKNOWN};
    
    if (!dxbc_data || dxbc_size == 0) {
        result.error = TRANSLATE_ERR_INVALID_INPUT;
        return result;
    }
    
    std::lock_guard<std::mutex> lock(g_translate_mutex);
    set_last_error(nullptr);
    
    try {
        std::vector<uint8_t> dxbc_data_vec(dxbc_data, dxbc_data + dxbc_size);
        std::vector<uint8_t> spirv_bytes = Extract::translateShader(std::move(dxbc_data_vec));
        
        if (spirv_bytes.size() % 4 != 0) {
            set_last_error("Translated SPIR-V size not multiple of 4");
            result.error = TRANSLATE_ERR_COMPILE_FAILED;
            return result;
        }
        
        size_t word_count = spirv_bytes.size() / 4;
        uint32_t* words = (uint32_t*)std::malloc(spirv_bytes.size());
        if (!words) {
            set_last_error("Out of memory allocating SPIR-V buffer");
            result.error = TRANSLATE_ERR_OOM;
            return result;
        }
        
        std::memcpy(words, spirv_bytes.data(), spirv_bytes.size());
        
        result.words = words;
        result.word_count = word_count;
        result.error = TRANSLATE_OK;
        return result;
    } catch (const std::exception& e) {
        set_last_error(e.what());
        result.error = TRANSLATE_ERR_COMPILE_FAILED;
        return result;
    } catch (...) {
        set_last_error("Unknown error during translation");
        result.error = TRANSLATE_ERR_COMPILE_FAILED;
        return result;
    }
}

void translate_free_words(uint32_t* words) {
    if (words) std::free(words);
}

const char* translate_get_last_error(void) {
    if (g_last_error.empty()) return "No error";
    return g_last_error.c_str();
}

} // extern "C"
