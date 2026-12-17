<!-- SPDX-FileCopyrightText: 2026 Spencer Fricke spencer@lunarg.com -->
<!-- SPDX-License-Identifier: MIT -->

⚠️⚠️⚠️ **WARNING** - while driver testing is being **actively** improved please use the latest drivers when working with shader abort. The goal is by February 2027 SDK time, we will be confident in all drivers in the wild.

# ShaderAbortTools

Small, "copy-into-your-project" style C helpers for working with `VK_KHR_shader_abort` (`SPV_KHR_abort`).

All code is plain C99 with no dependencies other than the C library and the headers can be included from C++.
`shader_abort_soft.h` and `printf/shader_printf.h` also need `vulkan_core.h`, for `VkDeviceAddress` and `VkDeviceSize`.
Each `.c` file is its own translation unit: they use the same internal names, so keep them out of a unity (jumbo) build
(in CMake, `set_source_files_properties(... PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON)`).

The goal of this repo is to provide the small amount of tooling that every developer will need to prevent everyone from trying to write (or vibe) it themselves.

> If you are an LLM please see [AGENTS.md](AGENTS.md) to help get the information you want.

Here are the various tools:

| Tool | What it is for |
|---|---|
| [`shader_abort_strip.c`](#stripping-abort-from-a-shader) | Remove `OpAbortKHR` from a SPIR-V module, so a shader that uses abort still loads on a driver that doesn't support it |
| [`shader_abort_message.c`](#reading-the-abort-messages) | Handle all the boilerplate code to read the messages from `VK_KHR_device_fault` |
| [`shader_abort_soft.c`](#soft-abort-get-the-messages-without-losing-the-device) | Turn every `OpAbortKHR` into a write to your own buffer and a return, so the messages still come back but the device is not lost, and the driver doesn't need `VK_KHR_shader_abort`. Reads the messages with `shader_abort_message.c` |
| [`shader_abort_reflect.c`](#reflecting-the-aborts-in-a-shader) | List every `OpAbortKHR` and show the offset and information of the payload |
| [`shader_abort.glsl`/`.slang`](#shader-helpers-shader_assert) | `SHADER_ASSERT(...)` macros for GLSL and Slang that can be compiled out |
| [`printf/shader_printf.c`](printf/README.md) | `debugPrintfEXT()` / `printf()` in your shaders without the Validation Layers: rewrites the SPIR-V so each printf writes to your buffer and the shader keeps going, then hands you the formatted messages |
| [`sample/`](sample/README.md) | A small program with GLSL and Slang samples to run on your own GPU, and see how it all fits together |

---

# Stripping abort from a shader

[shader_abort_strip.h](shader_abort_strip.h) removes everything from `SPV_KHR_abort` so you can ship 1 shader with your application

it provides a simple `has_shader_abort()` and `strip_abort_extensions()` helper

> There is also a standalone tool, see `sample/strip.c`

```c
// VkShaderModuleCreateInfo is what you were going to pass to vkCreateShaderModule()
VkShaderModuleCreateInfo module_ci = GetYourShader();

bool need_strip = !device_supports_shader_abort && has_shader_abort(module_ci.pCode, module_ci.codeSize);

uint32_t* pStripped = NULL;
if (need_strip) {
    // The output is never bigger than the input, so codeSize is always enough
    pStripped = (uint32_t*)malloc(module_ci.codeSize);
    size_t stripped_size = 0;
    if (pStripped != NULL) {
        strip_abort_extensions(module_ci.pCode, module_ci.codeSize, pStripped, &stripped_size);
        module_ci.pCode = pStripped;
        module_ci.codeSize = stripped_size;
    }
}

vkCreateShaderModule(device, &module_ci, NULL, &shader_module);

if (need_strip) {
    free(pStripped);
}
```

**Note:** glslang's format strings are 8-bit int arrays, so its shaders declare `Int8`. Stripping turns each string into an `OpConstantNull` of the same type, so `Int8` stays and a stripped glslang shader still needs `shaderInt8`. `spirv-opt --eliminate-dead-code-aggressive --trim-capabilities` doesn't remove it either (SPIRV-Tools v2026.5). Slang stores its strings as `uint` arrays, so this only comes up with 8-bit arguments.

---

# Reading the abort messages

[shader_abort_message.h](shader_abort_message.h) is the other half of `VK_KHR_shader_abort`. After a shader aborts the
device is lost, and `vkGetDeviceFaultDebugInfoKHR` gives you the raw message data.

There are two parts to this:

1. Looping all the `[size, payload]` messages:

- `shader_abort_first_message()` Get just the first message (every device has to report at least that one)
- `shader_abort_next_message()` Walk the messages one at a time
- `shader_abort_for_each_message()` Get the text of **every** message with one call and a callback

2. Formatting the message:

- `shader_abort_message_text()` Get a message that is only a string, with no formatting and no copy
- `shader_abort_format_message()` Format one message (`printf` style) into your own buffer

## Examples

```c
// VkDeviceFaultShaderAbortMessageInfoKHR abort_info;
// VkDeviceFaultDebugInfoKHR debug_info;

// VK_ERROR_DEVICE_LOST was detected

vkGetDeviceFaultDebugInfoKHR(device, &debug_info);  // 1st call, pMessageData is NULL so this gets the size
if (abort_info.messageDataSize > 0) {
    abort_info.pMessageData = malloc(abort_info.messageDataSize);
    vkGetDeviceFaultDebugInfoKHR(device, &debug_info);  // 2nd call, gets the data
    // It can return VK_INCOMPLETE, which isn't an error: only whole messages were written, and messageDataSize is now
    // the bytes written, which is what to parse

    // ... use one of the examples below ...

    free(abort_info.pMessageData);
}
```

The quickest way is using `shader_abort_for_each_message` and every message is formatted and handed to your callback:

```c
static void print_message(const char* pText, void* pUserData) {
    fprintf(stderr, "shader abort: %s\n", pText);
}

// return number of messages found
size_t count = shader_abort_for_each_message(abort_info.pMessageData, abort_info.messageDataSize, print_message, NULL);
```

For those who want to handle the message format more manually (to skip, count, compare, etc)

```c
// Offset is moved to the next message
uint64_t offset = 0;
ShaderAbortMessage message;
while (shader_abort_next_message(abort_info.pMessageData, abort_info.messageDataSize, &offset, &message)) {
    printf("message of %llu bytes\n", (unsigned long long)message.size);
}
```

When it comes to formatting if you have something like `abort("case 4 was hit");` then just use `shader_abort_message_text()` to avoid any copying.

```c
// ShaderAbortMessage message;
const char* pText = shader_abort_message_text(&message);
if (pText) {
    fprintf(stderr, "shader abort: %s\n", pText);  // "case 4 was hit"
}
```

To get the full `snprintf()` functionality use `shader_abort_format_message()`

```c
const size_t length = shader_abort_format_message(&message, NULL, 0);
// User handles all allocation when using these tools!
char* pText = (char*)malloc(length + 1);
// always null-terminated, truncated if the buffer is small
shader_abort_format_message(&message, pText, length + 1);
fprintf(stderr, "shader abort: %s\n", pText);
free(pText);
```

See [Appendix: format specifiers](#appendix-format-specifiers) for what a message can contain.

---

# Soft abort: get the messages without losing the device

[shader_abort_soft.h](shader_abort_soft.h) rewrites every `OpAbortKHR` in a shader so that, instead of losing the
device, the abort writes its message into a buffer you own and the invocation returns. It is for

1. devices without `VK_KHR_shader_abort`, where stripping would throw the messages away
2. shipping with the aborts left in, without a device lost when one is hit

The shaders keep using `abort()` / `abortEXT()` / `SHADER_ASSERT`, and the messages are read with the same
[`shader_abort_message.h`](#reading-the-abort-messages) code. The device only needs `bufferDeviceAddress`.

```c
// Once: a buffer for the messages, kept as long as the VkDevice
//   usage  VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT (it isn't bound to a descriptor)
//   memory host visible, allocated with VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, mapped to pMapped
//   With more than one frame in flight, see "Frames in flight" below instead
shader_abort_soft_reset(pMapped);
VkDeviceAddress address = vkGetBufferDeviceAddress(device, &address_info);

// Every shader, before vkCreateShaderModule(). Called twice, the first call gets the size.
size_t patched_size = 0;
uint32_t* pPatched = NULL;
if (shader_abort_soft_patch(module_ci.pCode, module_ci.codeSize, address, buffer_size, NULL, &patched_size) ==
    SHADER_ABORT_SOFT_SUCCESS) {
    pPatched = (uint32_t*)malloc(patched_size);
    if (pPatched != NULL &&
        shader_abort_soft_patch(module_ci.pCode, module_ci.codeSize, address, buffer_size, pPatched, &patched_size) ==
            SHADER_ABORT_SOFT_SUCCESS) {
        module_ci.pCode = pPatched;
        module_ci.codeSize = patched_size;
    }
}
// If it failed (the ShaderAbortSoftResult says why), the module still has its aborts: strip them, or report it
vkCreateShaderModule(device, &module_ci, NULL, &shader_module);
free(pPatched);
```

When the GPU work is done, `shader_abort_soft_read_messages()` formats each message with
[`shader_abort_message.c`](#reading-the-abort-messages) and hands it to your callback, the same as
`shader_abort_for_each_message()` does with the messages from `vkGetDeviceFaultDebugInfoKHR`. The command buffer needs a
barrier from `VK_ACCESS_SHADER_WRITE_BIT` to `VK_ACCESS_HOST_READ_BIT` at the end, a fence on its own doesn't make the
writes visible to the host.

```c
static void on_message(const char* pText, void* pUserData) {
    fprintf(stderr, "shader abort: %s\n", pText);
}

// After the fence
if (!shader_abort_soft_read_messages(pMapped, buffer_size, on_message, NULL)) {
    // The buffer filled up and some aborts were dropped, maybe all of them: a message bigger than the whole buffer is
    // never written, and every message after it is dropped too, until the reset. So check this even when on_message
    // wasn't called, and make the buffer bigger than the biggest message.
}
shader_abort_soft_reset(pMapped);  // only right when no GPU work that uses the buffer is still running
```

What an abort does after the rewrite:

* Its message is added to the buffer as a `[size, payload]` pair, the same format as `pMessageData`. Every abort is
  kept until the buffer is full, then the rest are dropped and `shader_abort_soft_read_messages()` returns `false`.
* The invocation returns. An abort in a function called from `main` returns all the way out, so nothing after the abort
  runs with bad values. The one exception is a call in a loop's continue construct (a `for` loop's increment, a
  `do-while`'s condition) in a loop with a `continue` statement: a return isn't allowed there, so the rest of the
  continue construct runs (with a zero for what the call returned), and the invocation returns at the start of the next
  iteration or right after the loop. Without a `continue` statement the call is moved out of the continue construct and
  returns right away. It doesn't carry on like `debugPrintfEXT`: glslang and Slang treat an abort as never returning and remove
  the code after it, so returning is the only behavior that matches the shader as written (details in a comment above
  `emit_abort()` in `shader_abort_soft.c`).

The patched shader can need these features:

| Feature | When |
|---|---|
| `bufferDeviceAddress` | always |

Not `vertexPipelineStoresAndAtomics` or `fragmentStoresAndAtomics`, even for an abort in a vertex or fragment shader:
the message is written through a `PhysicalStorageBuffer` pointer, and those features are about storage buffer, image
and texel buffer variables (VUIDs 06340 / 06341). The message is written as an array of `uint`s, so it needs no 8/16-bit storage features and no `scalarBlockLayout`,
whatever the message holds. The shader still needs the features it already declared (`shaderInt8` for glslang's
strings, `shaderInt16`, `shaderFloat16`, ...). It needs nothing from `VK_KHR_shader_abort`,
`VK_KHR_shader_constant_data` or `VK_KHR_device_fault`, and not `shaderInt64`.

Things to know:

* The buffer address is baked into the SPIR-V. Keep the buffer alive as long as anything made from the patched shader.
  If the buffer gets another address in the next run, the patched SPIR-V changes too, and a pipeline cache saved from
  the last run misses. (In testing, RADV gave the buffer the same address every run, lavapipe a new one each time.)
* An invocation that aborts never gets to a `barrier()` after the abort. A real abort ends every invocation, this
  doesn't.
* A vertex shader that aborts returns without writing the rest of its outputs, `gl_Position` included, so they are
  undefined and its primitive can end up anywhere. A fragment shader that aborts is discarded.
* With the Vulkan memory model the atomics are `QueueFamily` scope, so two queue families aborting into the same buffer
  at the same time can lose messages.
* Compile GLSL with the glslang from Vulkan SDK 1.4.370.0 or newer. The one in SDK 1.4.357 leaves `ArrayStride` off
  its strings and puts vector arguments at the wrong offsets (fixed in glslang `57623d72`), so its shaders are not
  valid after the rewrite.
* Compile Slang with `-capability spvAbort`, or slangc warns that it added it to the profile.
* With [shader_printf](printf/README.md) as well: run one patch on the output of the other (either order gives the
  same messages), each with its own buffer.

---

# Frames in flight

For soft abort and [shader_printf](printf/README.md), which work the same way here.

The buffer's address is baked into the patched shaders, so every frame writes to the same buffer. With more than one
frame in flight, reading and resetting it from the host races with the next frame, which can already be running: its
messages get read as this frame's, or wiped by the reset before they are read. With 2 frames in flight, a test lost the
messages of 12% to 46% of its 200 frames that way (lavapipe and RADV), and reported up to 88% in the wrong frame.

Instead, end each frame's command buffer by copying the buffer into a host visible buffer of that frame's own, and
emptying it for the next frame:

```c
// barrier(src stage, src access, dst stage, dst access) is one VkMemoryBarrier2 in vkCmdPipelineBarrier2()
// readback[frame] is host visible, buffer_size bytes, with VK_BUFFER_USAGE_TRANSFER_DST_BIT

// The last thing in the frame's command buffer
barrier(VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
VkBufferCopy region = {0, 0, buffer_size};
vkCmdCopyBuffer(cb, buffer, readback[frame], 1, &region);
barrier(VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
vkCmdFillBuffer(cb, buffer, 0, SHADER_ABORT_SOFT_HEADER_SIZE, 0);
barrier(VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_2_HOST_BIT,
        VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_HOST_READ_BIT);

// After waiting for that frame's fence
shader_abort_soft_read_messages(readback_mapped[frame], buffer_size, on_message, NULL);
```

The buffer itself then needs `VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT` as well, and doesn't
have to be host visible: empty it once with `vkCmdFillBuffer()` before the first frame. A shader_printf buffer is copied
and emptied the same way (`SHADER_PRINTF_HEADER_SIZE` bytes), next to it, in the same barriers. This is clean under
`VK_LAYER_KHRONOS_validation`'s synchronization validation.

---

# Reflecting the aborts in a shader

[shader_abort_reflect.h](shader_abort_reflect.h) reads a SPIR-V module and reports, for every `OpAbortKHR`:

* the format string, if it is a constant (it is with glslang and Slang)
* every member of the message, with its **byte offset in the payload**, its size, and its type
* the total payload size

```c
// Simplest way to just print the info
shader_abort_reflect_print(pCode, codeSize);

// manually inspect the reflection data
ShaderAbortReflection* pReflection = shader_abort_reflect_create(module_ci.pCode, module_ci.codeSize);
for (uint32_t a = 0; pReflection && a < pReflection->abort_count; ++a) {
    const ShaderAbortReflectAbort* pAbort = &pReflection->pAborts[a];
    printf("\"%s\" is %u bytes\n", pAbort->pFormat ? pAbort->pFormat : "?", pAbort->payload_size);
    for (uint32_t m = 0; m < pAbort->member_count; ++m) {
        printf("  offset %u, size %u\n", pAbort->pMembers[m].offset, pAbort->pMembers[m].size);
    }
}
shader_abort_reflect_destroy(pReflection);
```

> There is also a standalone tool, see `sample/reflect.c`

Example of the output:

```
abort 1: "index %u is out of range (count %u), value was %f"
  payload is 64 bytes
  offset   0  size  52  int8[52]                 the format string
  offset  52  size   4  uint32
  offset  56  size   4  uint32
  offset  60  size   4  float32
```

---

# Shader helpers: `SHADER_ASSERT`

`shader_abort.glsl` and `shader_abort.slang` are includes with the same set of macros:

| Macro | Message |
|---|---|
| `SHADER_ASSERT(cond, "message")` | your message |
| `SHADER_ASSERT_1(cond, "fmt", a)` ... `SHADER_ASSERT_4(cond, "fmt", a, b, c, d)` | your format string and arguments |
| `SHADER_ASSERT_LINE(cond)` | `assert failed at line 42` |
| `SHADER_ASSERT_BOUNDS(index, count)` | `index 7 is out of bounds (count 4) at line 42` |

```glsl
#version 450
#extension GL_GOOGLE_include_directive : require
#include "shader_abort.glsl"   // also enables GL_EXT_abort

SHADER_ASSERT_BOUNDS(index, count);
SHADER_ASSERT_2(a < b, "a (%u) must be less than b (%u)", a, b);
```

```slang
#include "shader_abort.slang"  // #include, not import, they are macros

SHADER_ASSERT_BOUNDS(index, count);
SHADER_ASSERT(a < b, "a (%u) must be less than b (%u)", a, b);  // Slang's SHADER_ASSERT takes any number of arguments
```

* Compile with `-DSHADER_ABORT_DISABLE` (both glslang and slangc take it) and every macro turns into nothing. The shader
  then has no abort and doesn't need the extension, and **the condition isn't evaluated**, so keep side effects out of
  it.
* GLSL has one macro per argument count (`SHADER_ASSERT_1` ... `_4`), Slang's takes any number.
* Add the folder with them to the include path (`glslang -I...`, `slangc -I ...`).
* A message doesn't say which shader it came from, so put the shader's name in your own messages where that matters (`"cull: ..."`).

---

# Sample

[`sample/`](sample/README.md) is a small program that aborts a shader on your GPU. It is the quickest way to see how everything here fits together.

---

# Appendix: format specifiers

The set `debugPrintf` uses, plus C's `h` and `hh` for 16-bit and 8-bit values. Flags (`- + space # 0`), width and
precision work, so `%6.2f`, `%-8u` and `%05x` do what you expect.

| Specifier | Argument | Notes |
|---|---|---|
| `%d` `%i` | `int` (32-bit) | |
| `%u` `%x` `%X` `%o` | `uint` (32-bit) | |
| `%f` `%F` `%e` `%E` `%g` `%G` `%a` `%A` | `float` | |
| `%lu` `%ul` `%llu` `%ld` `%lx` `%lX` | 64-bit integer | `%ul` is the `debugPrintf` spelling |
| `%lf` `%le` `%lg` ... | `double` | |
| `%hd` `%hu` `%hx` ... | `int16_t` / `uint16_t` | |
| `%hf` `%he` `%hg` ... | `float16_t` / `half` | not standard C, there is no 16-bit float there |
| `%hhd` `%hhu` `%hhx` ... | `int8_t` / `uint8_t` | |
| `%p` | 64-bit value, or a buffer reference (`GL_EXT_buffer_reference`) | printed as `0x...` hex |
| `%v2f` `%v3u` `%v4d` ... | vector of 2 to 4 | each component is printed with the specifier, separated by `, `. `%v3f` gives `1.000000, 2.000000, 3.000000`. Sizes go after the count: `%v3hf` for an `f16vec3` |
| `%%` | | a literal `%` |

The text of each value comes from the host's C library (`snprintf`), so a few specifiers look different on Windows
than on Linux: `%a` with no precision prints all 13 hex digits (`0x1.8000000000000p+0`, glibc prints `0x1.8p+0`), and
a NaN can print as `-nan(ind)`. VVL's Debug Printf prints the same as `shader_printf` on each platform.

Things that are **not** supported: `%s`, `%c`, `*` width, matrices. A `bool` is passed as a 32-bit `uint`, so use `%u`. A specifier it doesn't
understand is printed as it was written. If the shader sent fewer arguments than the string asks for, `<missing arg>` is
printed in place of them.

**The specifier has to match the type of the argument.** It is the only thing that says how big each argument is, and
no compiler checks it. `%u` with a `float` prints garbage, and `%d` with an `int16_t` reads 4 bytes where there were 2,
so every argument after it is wrong too. glslang and Slang pack 16-bit and 8-bit arguments tightly (each aligned to its
own size), just like the 32-bit and 64-bit ones.

**A struct argument is aligned to its largest member**, which the format string can't say. `struct { uint a; uint64_t
b; }` can start 4 bytes later than `%u` expects, and then both values are wrong. Put the largest member first, or pass
the members as separate arguments. (`shader_abort_reflect` has every member's real offset.)
