# ReShade FX compiler (vendored)

This directory contains the ReShade FX compiler, used by the Android runtime to
compile `.fx` sources to SPIR-V. It is a source-only vendoring: no ReShade
runtime, no D3D/OpenGL backends, and no third-party shaders are included.

## Source

- Repository: <https://github.com/crosire/reshade>
- Commit: `e613e4daccf26a12c80d95603cc6a8a0cb11e67c`
- Path in the repository: `source/`
- License: BSD 3-Clause. See `LICENSE-ReShade.txt`.

The following files are copied byte-for-byte from that commit (except for the
Android `alloca` patch described below):

```
effect_codegen.hpp
effect_codegen_spirv.cpp
effect_expression.cpp
effect_expression.hpp
effect_lexer.cpp
effect_lexer.hpp
effect_module.hpp
effect_parser.hpp
effect_parser_exp.cpp
effect_parser_stmt.cpp
effect_preprocessor.cpp
effect_preprocessor.hpp
effect_symbol_table.cpp
effect_symbol_table.hpp
effect_symbol_table_intrinsics.inl
effect_token.hpp
```

Only the SPIR-V code generator is present. The HLSL, GLSL, DXBC and DXIL
backends, the ReShade runtime, the GUI and the shader repository are not
vendored.

## SPIR-V headers

`effect_codegen_spirv.cpp` includes `<spirv.hpp>` and `<GLSL.std.450.h>`.

- Repository: <https://github.com/KhronosGroup/SPIRV-Headers>
- Commit: `7845730cab6ebbdeb621e7349b7dc1a59c3377be`
- Files: `include/spirv/unified1/spirv.hpp`,
  `include/spirv/unified1/GLSL.std.450.h`
- License: MIT / Khronos. See `LICENSE-SPIRV-Headers.txt`.

Both files were verified identical to the upstream files at that commit.

## Android adaptations

Only one source change was made, in `effect_symbol_table.cpp`:

```cpp
#if defined(__ANDROID__)
#include <alloca.h> // alloca (bionic's <malloc.h> does not declare it)
#endif
```

Bionic's `<malloc.h>` does not declare `alloca`; the NDK's `<alloca.h>` defines
it as `__builtin_alloca`. The upstream `<malloc.h>` include is kept for the
other platforms. No other source file was modified.

The compiler is built as C++17. It has no Windows, Direct3D, OpenGL or ReShade
runtime dependency. `std::filesystem` and `std::from_chars` are provided by the
NDK's libc++.

## Usage

The Android wrapper is in `runtime/fx/fx_compiler.cpp`. It creates the SPIR-V
code generator with:

```cpp
reshadefx::create_codegen_spirv(true, false, false, false, false)
```

and calls `assemble_code_for_entry_point()` separately for the vertex and pixel
entry points recorded in each pass. See `runtime/fx/fx_compiler.hpp` for the
small wrapper API.
