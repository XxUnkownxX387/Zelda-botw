// ReShade FX compiler self-test. Enabled only by LARECOMP_FX_TEST=1.
//
// It compiles the embedded Example.fx and reports the techniques, passes, real
// entry point names, SPIR-V blob sizes and uniforms. It does not create any
// Vulkan object and does not run on the render thread (plat_init calls it
// before the emulator starts its threads).

#include "fx_test.h"

#include "fx_compiler.hpp"
#include "fx_example_source.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

void dump_blob(const char *directory, const char *name, const std::vector<uint32_t> &words) {
	if (directory == nullptr || *directory == '\0' || words.empty())
		return;

	char path[1024];
	std::snprintf(path, sizeof path, "%s/%s", directory, name);
	FILE *const file = std::fopen(path, "wb");
	if (file == nullptr) {
		std::fprintf(stderr, "[fx-test] could not write %s\n", path);
		return;
	}
	const size_t written = std::fwrite(words.data(), sizeof(uint32_t), words.size(), file);
	std::fclose(file);
	if (written != words.size())
		std::fprintf(stderr, "[fx-test] short write to %s\n", path);
	else
		std::fprintf(stderr, "[fx-test] dumped %s (%zu bytes)\n", path, words.size() * sizeof(uint32_t));
}

} // namespace

extern "C" int fx_selftest_if_requested(void) {
	const char *const enabled = std::getenv("LARECOMP_FX_TEST");
	if (enabled == nullptr || std::strcmp(enabled, "1") != 0)
		return 0;

	std::fprintf(stderr, "[fx-test] LARECOMP_FX_TEST=1: compiling Example.fx\n");

	const fx::CompileResult result = fx::compile_fx(kFxExampleSource, "Example.fx");

	if (!result.ok) {
		std::fprintf(stderr, "[fx-test] FAILED: %zu error(s)\n", result.errors.size());
		for (const std::string &error : result.errors)
			std::fprintf(stderr, "[fx-test] error: %s\n", error.c_str());
		return 1;
	}

	std::fprintf(stderr, "[fx-test] OK: %zu technique(s), %zu pass(es)\n",
		result.technique_count, result.passes.size());
	std::fprintf(stderr, "[fx-test] uniforms: %zu, UBO size: %u bytes\n",
		result.uniforms.size(), result.uniform_buffer_size);
	for (const fx::UniformInfo &uniform : result.uniforms)
		std::fprintf(stderr, "[fx-test]   uniform %s: offset %u, size %u\n",
			uniform.name.c_str(), uniform.offset, uniform.size);

	const char *const dump_dir = std::getenv("LARECOMP_FX_TEST_DUMP");
	size_t pass_index = 0;
	for (const fx::CompiledPass &pass : result.passes) {
		std::fprintf(stderr, "[fx-test] technique %s, pass %s\n",
			pass.technique_name.c_str(), pass.pass_name.empty() ? "(unnamed)" : pass.pass_name.c_str());
		std::fprintf(stderr, "[fx-test]   VS entry point: %s, blob: %zu bytes (%zu words)\n",
			pass.vs_entry_point.c_str(), pass.vs_spirv.size() * sizeof(uint32_t), pass.vs_spirv.size());
		std::fprintf(stderr, "[fx-test]   PS entry point: %s, blob: %zu bytes (%zu words)\n",
			pass.ps_entry_point.c_str(), pass.ps_spirv.size() * sizeof(uint32_t), pass.ps_spirv.size());

		if (dump_dir != nullptr) {
			char name[64];
			std::snprintf(name, sizeof name, "fx_pass%zu_vs.spv", pass_index);
			dump_blob(dump_dir, name, pass.vs_spirv);
			std::snprintf(name, sizeof name, "fx_pass%zu_ps.spv", pass_index);
			dump_blob(dump_dir, name, pass.ps_spirv);
		}
		++pass_index;
	}

	std::fprintf(stderr, "[fx-test] PASS\n");
	return 0;
}
