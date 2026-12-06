// ReShade FX -> SPIR-V compiler wrapper.
//
// Kept deliberately small: the runtime only needs the techniques/passes of an
// effect, the real entry point names and the two SPIR-V modules. The vendored
// compiler is used unmodified except for the Android alloca include.

#include "fx_compiler.hpp"

#include "effect_codegen.hpp"
#include "effect_parser.hpp"
#include "effect_preprocessor.hpp"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <sstream>
#include <utility>

namespace fx {
namespace {

constexpr uint32_t kSpirvMagic = 0x07230203u;
constexpr uint32_t kSpirvVersion13 = 0x00010300u;
constexpr uint32_t kOpEntryPoint = 15u;

void add_error(std::vector<std::string> &errors, const std::string &message) {
	errors.push_back(message);
}

// The compiler reports its errors as one newline-separated string.
void add_error_text(std::vector<std::string> &errors, const std::string &text) {
	std::istringstream lines(text);
	std::string line;
	while (std::getline(lines, line)) {
		if (!line.empty())
			errors.push_back(line);
	}
}

std::vector<uint32_t> to_words(const std::string &binary) {
	std::vector<uint32_t> words;
	words.reserve(binary.size() / 4);
	for (size_t i = 0; i + 4 <= binary.size(); i += 4) {
		const uint8_t *const bytes = reinterpret_cast<const uint8_t *>(binary.data() + i);
		words.push_back(static_cast<uint32_t>(bytes[0]) |
		                (static_cast<uint32_t>(bytes[1]) << 8) |
		                (static_cast<uint32_t>(bytes[2]) << 16) |
		                (static_cast<uint32_t>(bytes[3]) << 24));
	}
	return words;
}

// Walks the instruction stream to prove that the module is not truncated and
// that every instruction has a coherent word count.
bool validate_spirv(const std::vector<uint32_t> &words, const std::string &label,
                    std::vector<std::string> &errors) {
	if (words.size() < 5) {
		add_error(errors, label + ": SPIR-V module is too small (" + std::to_string(words.size()) + " words)");
		return false;
	}
	if (words[0] != kSpirvMagic) {
		add_error(errors, label + ": bad SPIR-V magic number");
		return false;
	}
	if (words[1] != kSpirvVersion13) {
		char version[16];
		std::snprintf(version, sizeof version, "%08x", words[1]);
		add_error(errors, label + ": unexpected SPIR-V version 0x" + std::string(version) + " (expected 0x00010300)");
		return false;
	}
	if (words[3] == 0) {
		add_error(errors, label + ": SPIR-V module has no IDs");
		return false;
	}

	size_t offset = 5;
	while (offset < words.size()) {
		const uint32_t word_count = words[offset] >> 16;
		if (word_count == 0) {
			add_error(errors, label + ": zero word count at instruction " + std::to_string(offset));
			return false;
		}
		if (offset + word_count > words.size()) {
			add_error(errors, label + ": truncated instruction at word " + std::to_string(offset));
			return false;
		}
		offset += word_count;
	}
	if (offset != words.size()) {
		add_error(errors, label + ": instruction stream does not end on a word boundary");
		return false;
	}
	return true;
}

std::vector<std::string> entry_point_names(const std::vector<uint32_t> &words) {
	std::vector<std::string> names;
	size_t offset = 5;
	while (offset < words.size()) {
		const uint32_t word_count = words[offset] >> 16;
		const uint32_t opcode = words[offset] & 0xFFFFu;
		if (word_count == 0 || offset + word_count > words.size())
			break;
		if (opcode == kOpEntryPoint && word_count >= 4) {
			std::string name;
			bool done = false;
			for (size_t i = offset + 3; i < offset + word_count && !done; ++i) {
				for (int byte = 0; byte < 4; ++byte) {
					const char c = static_cast<char>((words[i] >> (8 * byte)) & 0xFFu);
					if (c == '\0') {
						done = true;
						break;
					}
					name.push_back(c);
				}
			}
			names.push_back(std::move(name));
		}
		offset += word_count;
	}
	return names;
}

bool check_entry_point(const std::vector<uint32_t> &words, const std::string &expected,
                       const std::string &label, std::vector<std::string> &errors) {
	const std::vector<std::string> names = entry_point_names(words);
	if (names.size() != 1) {
		add_error(errors, label + ": expected exactly one OpEntryPoint, found " + std::to_string(names.size()));
		return false;
	}
	if (names[0] != expected) {
		add_error(errors, label + ": module entry point is '" + names[0] + "', expected '" + expected + "'");
		return false;
	}
	return true;
}

} // namespace

CompileResult compile_fx(const std::string &source, const std::string &source_name) {
	CompileResult result;

	std::string input = source;
	if (input.empty() || input.back() != '\n')
		input.push_back('\n');

	reshadefx::preprocessor preprocessor;
	if (!preprocessor.append_string(std::move(input), std::filesystem::path(source_name))) {
		add_error(result.errors, "preprocessor: append_string failed for '" + source_name + "'");
		return result;
	}
	add_error_text(result.errors, preprocessor.errors());
	if (!result.errors.empty())
		return result;

	std::unique_ptr<reshadefx::codegen> codegen(
		reshadefx::create_codegen_spirv(true, false, false, false, false));
	if (!codegen) {
		add_error(result.errors, "codegen: create_codegen_spirv returned null");
		return result;
	}

	reshadefx::parser parser;
	const bool parsed = parser.parse(preprocessor.output(), codegen.get());
	add_error_text(result.errors, parser.errors());
	if (!parsed || !result.errors.empty())
		return result;

	reshadefx::effect_module &module = codegen->module();
	result.technique_count = module.techniques.size();
	result.uniform_buffer_size = module.total_uniform_size;
	result.uniforms.reserve(module.uniforms.size());
	for (const reshadefx::uniform &uniform : module.uniforms)
		result.uniforms.push_back({uniform.name, uniform.offset, uniform.size});

	if (module.techniques.empty())
		add_error(result.errors, "effect: no technique found");

	for (const reshadefx::technique &technique : module.techniques) {
		for (const reshadefx::pass &pass : technique.passes) {
			CompiledPass compiled;
			compiled.technique_name = technique.name;
			compiled.pass_name = pass.name;
			compiled.vs_entry_point = pass.vs_entry_point;
			compiled.ps_entry_point = pass.ps_entry_point;

			if (compiled.vs_entry_point.empty() || compiled.ps_entry_point.empty()) {
				add_error(result.errors, "pass '" + technique.name + "/" + pass.name +
					"': this wrapper only supports graphics passes with both a vertex and a pixel shader");
				continue;
			}

			std::string vs_binary, ps_binary, assembly, codegen_errors;
			if (!codegen->assemble_code_for_entry_point(compiled.vs_entry_point, vs_binary, assembly, codegen_errors)) {
				add_error(result.errors, "pass '" + technique.name + "/" + pass.name +
					"': failed to assemble vertex entry point '" + compiled.vs_entry_point + "'");
				add_error_text(result.errors, codegen_errors);
				continue;
			}
			add_error_text(result.errors, codegen_errors);
			if (!result.errors.empty())
				continue;

			codegen_errors.clear();
			assembly.clear();
			if (!codegen->assemble_code_for_entry_point(compiled.ps_entry_point, ps_binary, assembly, codegen_errors)) {
				add_error(result.errors, "pass '" + technique.name + "/" + pass.name +
					"': failed to assemble pixel entry point '" + compiled.ps_entry_point + "'");
				add_error_text(result.errors, codegen_errors);
				continue;
			}
			add_error_text(result.errors, codegen_errors);
			if (!result.errors.empty())
				continue;

			if (vs_binary.size() % 4 != 0 || ps_binary.size() % 4 != 0) {
				add_error(result.errors, "pass '" + technique.name + "/" + pass.name +
					"': SPIR-V binary size is not a multiple of 4");
				continue;
			}

			compiled.vs_spirv = to_words(vs_binary);
			compiled.ps_spirv = to_words(ps_binary);

			if (!validate_spirv(compiled.vs_spirv, "VS '" + compiled.vs_entry_point + "'", result.errors) ||
			    !validate_spirv(compiled.ps_spirv, "PS '" + compiled.ps_entry_point + "'", result.errors))
				continue;
			if (!check_entry_point(compiled.vs_spirv, compiled.vs_entry_point, "VS", result.errors) ||
			    !check_entry_point(compiled.ps_spirv, compiled.ps_entry_point, "PS", result.errors))
				continue;

			result.passes.push_back(std::move(compiled));
		}
	}

	if (result.passes.empty() && result.errors.empty())
		add_error(result.errors, "effect: no vertex/pixel pass was produced");

	result.ok = result.errors.empty() && !result.passes.empty();
	return result;
}

} // namespace fx
