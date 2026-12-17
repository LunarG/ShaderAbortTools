<!-- SPDX-FileCopyrightText: 2026 Spencer Fricke spencer@lunarg.com -->
<!-- SPDX-License-Identifier: MIT -->

# Samples

A small program that runs an abort on your GPU and prints what comes back.

> **Running a sample loses the `VkDevice`.** That is what an abort does. The driver should recover, but this is a new
> extension, so save your work first.

## Build and run

```bash
cd sample/

# build
cmake -S . -B build
cmake --build build

# run
./build/sample
# (If on Windows)
build\Debug\sample.exe

# other samples
./build/sample format
./build/sample types --lang slang

./build/sample --help
```

Needs Vulkan headers with `VK_KHR_shader_abort` (Vulkan SDK 1.4.357.0 or newer), and a driver with `VK_KHR_shader_abort`,
`VK_KHR_shader_constant_data` and `VK_KHR_device_fault`.

| Sample | Shows |
|---|---|
| `basic` (default) | `abort("Hello from the basic sample!")`, read with `shader_abort_message_text()` |
| `format` | A `printf` style message, with arguments from push constants |
| `types` | Vectors (`%v3u`), signed, hex with flags and width (`%08x`), precision (`%.2f`) |
| `multiple` | 4 invocations abort. Prints every message the device reports, which may be just one |
| `each` | The `multiple` shader, read with `shader_abort_for_each_message()`: one call and a callback, no loop |
| `assert` | `SHADER_ASSERT_LINE`. 4 invocations fail the same assert, so repeated messages are counted instead of printed |
| `large` | 4096 invocations abort with the same message, about 160 KiB. Will handle `VK_INCOMPLETE` |

## Soft abort, on any device

`soft` runs the same samples with the shader rewritten by `shader_abort_soft.c`. Each abort writes its message to a
buffer and returns, so the device is not lost and the driver only needs `bufferDeviceAddress`. It submits twice to
show the device is still fine after an abort.

```bash
./build/soft
./build/soft format --lang slang
./build/soft large     # the buffer fills up, the rest of the messages are dropped
```

## printf, on any device

`printf` runs a shader with `debugPrintfEXT()` (or Slang's `printf()`), rewritten by
[`printf/shader_printf.c`](../printf/README.md), with no layer. The messages are passed to `vkSubmitDebugUtilsMessageEXT`,
so they come out of the app's own debug messenger. The driver only needs `bufferDeviceAddress`.

```bash
./build/printf
./build/printf --lang slang
```

## Standalone tools

`strip` and `reflect` are small wrappers around `shader_abort_strip.c` and `shader_abort_reflect.c` that work on any SPIR-V file (not GPU needed).

```bash
# removes the aborts, out.spv defaults to stripped.spv
./build/strip shader.spv [out.spv]

# prints every abort and where its message values are
./build/reflect shader.spv
```

## Changing the shaders

After changing a shader, rebuild the `.spv` files. From the `sample/shaders` directory:

```
# GLSL (glslang from Vulkan SDK 1.4.370.0 or newer, see "Things to know" in ../README.md)
glslang -V --target-env vulkan1.2 -I../.. samples.comp -o samples_glsl.spv

# Slang
slangc samples.slang -I ../.. -target spirv -profile spirv_1_5 -capability spvAbort -entry main -stage compute -o samples_slang.spv

# printf.c (any glslang)
glslang -V --target-env vulkan1.2 printf.comp -o printf_glsl.spv
slangc printf.slang -target spirv -profile spirv_1_5 -capability SPV_KHR_non_semantic_info -entry main -stage compute -o printf_slang.spv
```
