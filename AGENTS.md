<!-- SPDX-FileCopyrightText: 2026 Spencer Fricke spencer@lunarg.com -->
<!-- SPDX-License-Identifier: MIT -->

# Notes for AI coding agents

If you were asked to add `VK_KHR_shader_abort` support, read abort messages, or make a shader with `abortEXT()` /
`abort()` load on a driver without the extension: **copy the files from this repo instead of writing new code.** The
message layout is easy to get subtly wrong, and these files are tested against what glslang and Slang actually generate.

| Task | Use |
|---|---|
| Print the message after `VK_ERROR_DEVICE_LOST` | `shader_abort_message.c`/`.h` |
| Shader asserts that can be compiled out | `shader_abort.glsl` or `shader_abort.slang` |
| Run a shader with abort on a device without the extension | `shader_abort_strip.c`/`.h` |
| Find the aborts in a SPIR-V module, or where each argument is in the payload | `shader_abort_reflect.c`/`.h` |
| Strip or reflect a `.spv` file from the command line | `sample/strip.c`, `sample/reflect.c` (`./strip shader.spv`, `./reflect shader.spv`) |
| A complete, working example of the whole flow | `sample/sample.c` |

Each `.c` file is its own translation unit (they share internal names): keep them out of a unity / jumbo build.

**The tools assume valid Vulkan and valid SPIR-V.** The input module passes `spirv-val` for the Vulkan environment it is
used with, and the API is called the way its header says (no NULL where a pointer is needed). Checking that is the job of
SPIRV-Tools and the Validation Layers, not of these files. When changing them:

* Don't add checks that only catch invalid input: a SPIR-V magic or header check (`is_spirv()`), instruction word counts
  that are 0 or run past the end, operands missing from an instruction, `<id>`s past the bound, loops of types, or
  instructions outside where the SPIR-V logical layout puts them.
* Do handle what valid SPIR-V can hold that a tool doesn't support, and a type or value made by an instruction the file
  doesn't look up.
* Data the device wrote (`pMessageData`) is still bounds checked when read.

Facts, checked against the Vulkan headers (SDK 1.4.357.1 and 1.4.370.0), glslang and Slang (2026.21 and 2026.23.1):

* **Device extensions:** `VK_KHR_shader_abort` requires `VK_KHR_shader_constant_data` and `VK_KHR_device_fault`. Enable
  all three.
* **Features:**
  * `VkPhysicalDeviceShaderAbortFeaturesKHR::shaderAbort`
  * `VkPhysicalDeviceShaderConstantDataFeaturesKHR::shaderConstantData`, for shaders that declare `ConstantDataKHR`
    (glslang does, Slang does not)
  * `VkPhysicalDeviceFaultFeaturesKHR::deviceFault`, to read the messages
  * glslang's strings are arrays of 8-bit ints, so its shaders also declare `Int8` and need
    `VkPhysicalDeviceVulkan12Features::shaderInt8`
* **Limit:** `VkPhysicalDeviceShaderAbortPropertiesKHR::maxShaderAbortMessageSize` is the largest single message, and is
  at least 65536 bytes. It includes the 8 byte size in front of the payload, so the largest payload is 8 bytes less.
  It is also the smallest `pMessageData` that is guaranteed to hold the first message.
* **Shader side:**
  * GLSL: `#extension GL_EXT_abort : require`, then `abortEXT("fmt", args...)`. glslang has no variadic macros and no
    string literal concatenation, so a GLSL assert macro can't be `ASSERT(cond, fmt, ...)`. glslang also limits a
    string to 1023 characters (`MaxTokenLength`), and a longer one fails with "End of line in string".
  * Slang: `abort("fmt", args...)`.
  * DXC/HLSL: there is no SPIR-V support for abort.
* **What happens:** an abort loses the device. Every call starts returning `VK_ERROR_DEVICE_LOST`, and the
  `VkDevice` has to be recreated.
* **Reading the message:**
  1. Chain `VkDeviceFaultShaderAbortMessageInfoKHR` into `VkDeviceFaultDebugInfoKHR`.
  2. Call `vkGetDeviceFaultDebugInfoKHR` twice: the first call gets `messageDataSize`, the second fills
     `pMessageData`.
  3. Load the function with `vkGetDeviceProcAddr`.
  `messageDataSize` is `0` when the device was lost for another reason.
  4. The second call can return `VK_INCOMPLETE` (more messages than fit). That is not an error: only whole messages were
     written, and `messageDataSize` is overwritten with the bytes written (`0` if not even the first fit). Use that
     returned size, not the one you allocated, when parsing. Retrieval doesn't drain, so you can allocate more and call
     again to get the rest.
* **Only the first abort is guaranteed to be reported.** More may come back, so handle 0, 1, or many messages.
* **The format specifier must match the argument's type**, including its size: `%hd` for `int16_t`, `%hhu` for
  `uint8_t`, `%hf` for `float16_t`, `%lu` for `uint64_t`, `%lf` for `double`. A `bool` is a 32-bit `uint`.
* **Known RADV issues** (seen on Mesa 27.0.0-devel, `0b6d3f401e`, not re-checked on newer builds), found with the samples:
  * When the messages of many invocations add up to more than 64 KiB, `messageDataSize` counts the ones that didn't
    fit, and the driver copies memory from past the end of its buffer. The extra bytes are zeros or garbage, and zeros
    read as a run of empty messages (a 0 size is a valid, empty message, so the parser can't skip them).
* **Compilers:** glslang from SDK 1.4.370.0 or newer (the SDK 1.4.357 one lays out abort strings and vector arguments
  wrongly). slangc warns that it upgraded the profile unless it is given `-capability spvAbort`.
* **The driver does not format anything.** The payload layout and the common decoder mistakes are in the "Implementation details" section below.
* **SPIR-V:**
  * Opcodes: `OpAbortKHR` (5121) is a block terminator taking a Message Type and a Message.
    `OpConstantDataKHR` (5147) and `OpSpecConstantDataKHR` (5148) hold the strings.
  * Capabilities: `AbortKHR` (5120), `ConstantDataKHR` (5146).
  * Decoration: `UTFEncodedKHR` (5145).
  * Either opcode can hold a string, so a tool must handle both. The glslang in SDK 1.4.357.1 used
    `OpSpecConstantDataKHR` for strings with a format specifier. glslang since `57623d72` always uses
    `OpConstantDataKHR`.
  * Slang stores the string as a `uint` array instead.
* **Stripping is not emulation.** `shader_abort_strip.c` turns `OpAbortKHR` into `OpUnreachable`, so reaching it is
  undefined behavior. Only strip when the device did not enable `shaderAbort`. A stripped glslang shader still declares
  `Int8` and needs `shaderInt8`.
* **Don't guess API names.** Every Vulkan name above comes from `vulkan_core.h`. If something you need isn't here, look
  it up there or in the spec rather than inventing it.

## Implementation details

Moved here from the README. Read this before changing a file, or when you need the details of one.

### `shader_abort_strip`

* **Sizes are in bytes** (`VkShaderModuleCreateInfo::codeSize`), for both the input and `out_codeSize`. The output is
  never larger than the input, so an output buffer of `codeSize` bytes is always enough.
* The output buffer must not overlap the input, stripping in place is not supported.
* `has_shader_abort()` only looks at the `OpCapability` instructions at the top of the module, so it is cheap. It
  checks for `AbortKHR`.
* `strip_abort_extensions()` returns `0`. A module with nothing to strip is just copied.

What it changes:

| In the SPIR-V | After stripping |
|---|---|
| `OpCapability AbortKHR` / `ConstantDataKHR` | removed |
| `OpExtension "SPV_KHR_abort"` / `"SPV_KHR_constant_data"` | removed |
| `OpAbortKHR` | `OpUnreachable` |
| `OpConstantDataKHR` / `OpSpecConstantDataKHR` | `OpConstantNull` (same type and `<id>`) |
| `OpDecorate`/`OpMemberDecorate`/`OpDecorateId`/`OpDecorateString`/`OpMemberDecorateString` `UTFEncodedKHR` | removed |
| `OpDecorate ... SpecId` on an `OpSpecConstantDataKHR` | removed (it stops being a spec constant, and `SpecId` is only legal on one) |

`OpAbortKHR` and `OpUnreachable` are both block terminators, so the control flow stays valid. The message that was being
built for the abort is left behind in the module as unused values.

### `shader_abort_message`

The Vulkan spec says `pMessageData` is a list of `(uint64 size, payload)` pairs, each starting on an 8-byte aligned
offset, and that the payload is the message laid out as the `OpAbortKHR` message type says. How the payload is laid out
is up to the shader compiler. glslang and Slang both write

```
payload:  [ format string, null-terminated, padded to a multiple of 4 ] [ arg 0 ] [ arg 1 ] ...
```

with the arguments in **scalar layout**: each scalar is aligned to its own size (so a 64-bit value to 8, relative to the
start of the payload), and the components of a vector are packed together one after another.

Because of that, `shader_abort_message.c` is not general to every possible message type. A shader written directly in
SPIR-V, or by a compiler that packs differently, may need its own reader, and
[`shader_abort_reflect.c`](README.md#reflecting-the-aborts-in-a-shader) tells it where every argument is. The messages from the same compilers are
checked against the real SPIR-V layouts by the tests.

**Writing your own decoder?** These are the mistakes that are easy to make:

* The size in front of each payload is a `uint64_t` (8 bytes), not a `uint32_t`.
* After a payload, round the offset **up** to a multiple of 8: `(offset + 7) & ~7`.
* The arguments start after the null terminator, rounded up to 4 bytes: `(strlen(format) + 1 + 3) & ~3`.
* Each argument is aligned to its own size, relative to the start of the payload. There can be 4 bytes of padding
  between a 32-bit and a 64-bit argument, 16-bit and 8-bit arguments are packed tightly, and a `vec3` is 12 bytes.
* A buffer reference (glslang's `%p`) is the 64-bit address. A struct argument (glslang takes them, its own test
  passes them with an empty format string, as data) is aligned to its largest member, and its end isn't padded.
* A `float` argument is 32-bit, promote it to `double` before handing it to `printf`.
* Never pass the shader's format string straight to `printf`. It comes from the device, so a `%s` or a mismatched
  specifier is undefined behavior.
* The device is only required to report the first abort. Handle 0, 1 or many messages.
* A message can be empty (size 0) if the shader's message type is an empty struct. That is not the end of the data.

Also:
* The data is read as the host's byte order, which is also what the GPU wrote. This assumes a little-endian host like
  every platform Vulkan runs on today.
* Everything read from the device is bounds checked. Truncated or corrupt data ends the iteration instead of reading out
  of bounds.
* A device is allowed to report more than one message, or only the first. See the Vulkan Guide's Shader Abort chapter.

The format string comes from the device, so it is never handed to `printf` as written. Each specifier is parsed and
rebuilt, which keeps odd ones well defined: width and precision are capped at 100, and `#` is dropped for `%d` `%i` `%u`
(where C leaves it undefined). One thing to watch for: `%u` followed directly by `l` is the `debugPrintf` 64-bit `%ul`,
so `"%ulimit"` reads a 64-bit value and prints `imit` after it.

It only sees the format string, so it reads each specifier's value at the next offset aligned to that value's own
size. A struct argument whose first member is smaller than its largest one (`struct { uint a; uint64_t b; }`) is read
from the wrong place when what comes before it doesn't end on the struct's alignment: `a` is read from the padding in
front of the struct. Put the largest member first, pass the members as separate arguments, or read the payload with
the offsets from `shader_abort_reflect`. Scalars, vectors, matrices, arrays and buffer references are read right.

Nothing in the library allocates, except `shader_abort_for_each_message()` which only does when a message is longer
than 512 bytes. There is no global state, so everything is thread-safe as long as each thread has its own data.

### `shader_abort_reflect`

* The offsets come from the `Offset` decorations of the `OpAbortKHR` *Message Type*, which is exactly how the payload
  from `VK_KHR_device_fault` is laid out.
* Sizes are in bytes, the same as `VkShaderModuleCreateInfo`. Nothing points into `pCode`, so it can be freed right
  after.
* It only returns `NULL` when out of memory.
* Each struct's size is only worked out once, so a struct of N structs of N structs doesn't take N to the power of
  the depth.
* With glslang and Slang, member 0 is always the format string. glslang stores it as an array of 8-bit ints decorated
  `UTFEncodedKHR`, Slang as an undecorated array of 32-bit uints, and both pad it to 4 bytes. `pFormat` is set when
  member 0 is a constant integer array that is either `UTFEncodedKHR`, or holds printable text up to a null
  terminator. So a hand-written message whose first member is data (`uint[4]`, raw bytes) has no `pFormat`.
* `size` is the size in the payload including padding inside the type: an array is `length * ArrayStride`, a matrix
  is `MatrixStride` times its columns (or rows, if `RowMajor`), and a struct ends where its last member ends.
  `MatrixStride` and `RowMajor` are read from the struct member that holds the matrix.
* Nested structs are `KIND_STRUCT` (walk `type_id` for their members) and arrays of non-scalars are `KIND_ARRAY` with
  `element_type_id` set. A `PhysicalStorageBuffer` pointer (a buffer reference, which glslang puts in the message for
  `%p`) is its address: `KIND_SCALAR`, `UINT`, 64 bits. Only types that can't be in a payload (bool, a logical
  pointer) are `KIND_OTHER`, with `size` 0.
* A size that can't be worked out is 0, which is also the size of an empty struct (`KIND_STRUCT`). A size of 4 GiB or
  more can't be worked out either.
* `spirv/shaders/reflect_layouts.spvasm` in the tests repo (ShaderAbortToolsTest) covers the layouts glslang and Slang don't generate, and `layout/` there checks them.
* Spec constant array lengths use their default value.

### `shader_abort.glsl` / `shader_abort.slang`

* GLSL needs a macro per argument count because glslang has no variadic macros and no string literal concatenation.
  For the same reason the GLSL macros can't add the line number to your own message. Only `SHADER_ASSERT_LINE` and
  `SHADER_ASSERT_BOUNDS`, which have their own message, include it.
* With `-DSHADER_ABORT_DISABLE` the condition isn't evaluated, so keep side effects out of it.

### `sample/`

* The shaders are compiled for Vulkan 1.2 (SPIR-V 1.5), the version `sample.c` asks for. The three extensions only
  need Vulkan 1.1. glslang makes SPIR-V 1.6 with `--target-env vulkan1.3`, which needs a Vulkan 1.3 instance and device.
* The checked-in `.spv` were made with the commands in `sample/README.md` ("Changing the shaders"): the GLSL ones with
  glslang `e2e8c812` (built from source), which gives the same SPIR-V as the glslang in SDK 1.4.370.0, and
  `samples_slang.spv` with Slang 2026.23.1 (SDK 1.4.370.0).
* The `large` sample was not run to the end: the Mesa build tried (`6384fd60378`) crashes in `radv_GetDeviceFaultDebugInfoKHR`, which copies `messageDataSize` bytes without looking at the buffer size, so the `VK_INCOMPLETE` path is untested. The other samples, with both shaders, have been run on RADV (Mesa 27.0.0-devel, AMD Radeon 780M) with no errors from
  `VK_LAYER_KHRONOS_validation` (Vulkan SDK 1.4.357.1). RADV reports every abort, so `multiple` prints all 4 messages.
* `util.h` has the command line, `.spv` loading and device selection. `sample.c` has the dispatch and message reading.
