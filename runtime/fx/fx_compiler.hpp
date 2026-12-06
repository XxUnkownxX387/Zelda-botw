// ReShade FX -> SPIR-V compiler wrapper.
//
// This is the only interface between the runtime and the vendored ReShade FX
// compiler (third_party/reshadefx). It does not touch Vulkan: it only parses an
// effect and returns the SPIR-V modules for its passes.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace fx {

// One graphics pass of one technique. The entry point names are the names the
// compiler generated (they are not "main").
struct CompiledPass {
	std::string technique_name;
	std::string pass_name;
	std::string vs_entry_point;
	std::string ps_entry_point;
	std::vector<uint32_t> vs_spirv; // complete SPIR-V module, little-endian words
	std::vector<uint32_t> ps_spirv;
};

struct UniformInfo {
	std::string name;
	uint32_t offset = 0;
	uint32_t size = 0;
};

struct CompileResult {
	bool ok = false;
	std::vector<std::string> errors;
	std::vector<CompiledPass> passes;
	std::vector<UniformInfo> uniforms;
	uint32_t uniform_buffer_size = 0;
	size_t technique_count = 0;
};

// Compiles an effect source. A final newline is added if the source does not
// have one. All preprocessor/parser/codegen errors are reported in `errors`.
CompileResult compile_fx(const std::string &source, const std::string &source_name);

} // namespace fx
