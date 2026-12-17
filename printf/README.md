<!-- SPDX-FileCopyrightText: 2026 Spencer Fricke spencer@lunarg.com -->
<!-- SPDX-License-Identifier: MIT -->

# shader_printf: Debug Printf without a layer

`shader_printf.c` / `shader_printf.h` give you `debugPrintfEXT()` (GLSL) and `printf()` (Slang, HLSL) in an app,
without `VK_LAYER_KHRONOS_validation`. It does what the Validation Layers' Debug Printf does, but because it is a
library the app calls, it can assume things a layer can't:

* The device has `bufferDeviceAddress`.
* The app hands over the SPIR-V before `vkCreateShaderModule`, and the `VkDeviceAddress` of a buffer it made.
* The app asks for the messages when it wants them, and decides where they go: a callback gets the text of each one.
  `printf()` to stdout is no use in a Windows GUI app or on Android, so nothing here prints.

It is two files of plain C99 (they also build as C++) that only need `vulkan_core.h`, for `VkDeviceAddress` and
`VkDeviceSize`, so an app can ship it.

## Using it

```c
#include "shader_printf.h"

// 1. A buffer for the messages, made with VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, its memory allocated with
//    VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT and host visible so it can be read without a copy. Empty it once before it
//    is first used. With more than one frame in flight, see "Frames in flight" in ../README.md instead.
shader_printf_reset(pMapped);
VkDeviceAddress address = vkGetBufferDeviceAddress(device, &address_info);

// 2. Rewrite the SPIR-V. Returns NULL if it can't (the end of "How it works" says when), free() it when done.
//    A printf it can't write (a "%s" with a string, ...) is removed, and on_warning gets the reason. It can be NULL.
size_t patched_size = 0;
uint32_t* pPatched = shader_printf_patch_alloc(pCode, code_size, address, buffer_size, &patched_size, on_warning, pUserData);
// ... vkCreateShaderModule with pPatched, the rest is unchanged

// Or into your own memory, like a Vulkan enumerate (the first call gets the size). Each call does all the work, so
// this is twice the time of shader_printf_patch_alloc(): about 15 ms each for a 1 MB module with 1000 printfs. The
// warnings only come from the second call.
if (shader_printf_patch(pCode, code_size, address, buffer_size, NULL, &patched_size, NULL, NULL)) {
    pPatched = malloc(patched_size);
    shader_printf_patch(pCode, code_size, address, buffer_size, pPatched, &patched_size, on_warning, pUserData);
}

// 3. After the GPU work, and a barrier from VK_ACCESS_SHADER_WRITE_BIT to VK_ACCESS_HOST_READ_BIT
if (!shader_printf_read_messages(pMapped, buffer_size, on_message, pUserData)) {
    // the buffer filled up and some messages were dropped
}
shader_printf_reset(pMapped);  // only right when no GPU work that uses the buffer is still running
```

### Sending the messages to the debug messenger

To have the messages show up with every other Vulkan message, pass them on to `vkSubmitDebugUtilsMessageEXT` from
the callback (this is what [`sample/printf.c`](../sample/printf.c) does):

```c
static void on_message(const char* pText, void* pUserData) {
    VkDebugUtilsMessengerCallbackDataEXT data = {VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CALLBACK_DATA_EXT};
    data.pMessageIdName = "shader_printf";
    data.pMessage = pText;
    vkSubmitDebugUtilsMessageEXT(instance, VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT,
                                 VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT, &data);
}
```

`VK_EXT_debug_utils` is only needed for that. The library itself uses no Vulkan calls.

### Things to know

* **Device features:** `bufferDeviceAddress`, and whatever the shader already needed (`shaderInt64` for a `uint64_t`
  argument, ...). Not needed: `VK_KHR_shader_non_semantic_info`, `shaderInt64` for the buffer address,
  `scalarBlockLayout`, any 8/16-bit storage feature, or `vertexPipelineStoresAndAtomics` / `fragmentStoresAndAtomics`
  (the writes go through a `PhysicalStorageBuffer` pointer, and those features are about storage buffer, image and
  texel buffer variables, VUIDs 06340 / 06341). Tested on lavapipe with both off, with `VK_LAYER_KHRONOS_validation`
  quiet.
* **The buffer address is baked into the patched SPIR-V.** Keep the buffer alive as long as any pipeline made from it.
  The output size doesn't depend on the address, so the size call can use 0, or any address that is a multiple of 8.
* **One buffer can be shared** by any number of patched modules, also while they run at the same time: they all reserve
  space with the same atomic.
* **Frames in flight:** every frame writes to the same buffer (its address is in the SPIR-V), so reading and resetting
  it from the host races with the frame that is still running. Copy it out and empty it on the GPU at the end of each
  frame instead, see [Frames in flight](../README.md#frames-in-flight).
* **Slang:** compile with `-capability SPV_KHR_non_semantic_info`, or slangc warns that it added it to the profile.
* **Only whole messages are written.** When the buffer is full, later messages are dropped and
  `shader_printf_read_messages()` returns `false`. A 64 KiB buffer holds about a thousand short messages. A printf
  whose message is bigger than the whole buffer is never written, but still counts in `requestedSize`, so every message
  after it is dropped too, until the reset. Make the buffer bigger than the biggest message. The patched size can depend
  on `bufferSize` because of this.
* **The messages are in the order the GPU wrote them,** which isn't the order of the invocations.
* **Nothing is added to the message**, like the invocation ID or the shader stage. Print `gl_GlobalInvocationID` (or
  whatever tells you where it came from) yourself. This is the same as the Validation Layers with `printf_verbose` off.
* **Fragment shader helper invocations print nothing**, because their stores have no effect. Same as the Validation
  Layers. The AMD proprietary Windows driver 23.20.60.05 doesn't drop them: a helper invocation that passes the
  printf's condition writes a copy of its message over the first messages in the buffer, and the ones after it are
  lost. Put `!gl_HelperInvocation` in the condition of a fragment shader's printf there.
* A shader that isn't patched still runs: the driver ignores `NonSemantic.DebugPrintf` (with
  `VK_KHR_shader_non_semantic_info`, core in Vulkan 1.3). So the printfs can stay in the shaders, and the app patches only
  when it wants the messages.
* There is no global state. Every function is thread-safe as long as each thread has its own data.
  `shader_printf_patch()` allocates scratch memory and frees it before returning, `shader_printf_patch_alloc()` also
  allocates what it returns. `shader_printf_read_messages()` only
  allocates for a message longer than 512 characters.

## Format string

The same as the Validation Layers' Debug Printf (their
[docs](https://github.com/KhronosGroup/Vulkan-ValidationLayers/blob/main/docs/debug_printf.md#debug-printf-format-string)):
`%`[*flags*][*width*][`.`*precision*][`v2`|`v3`|`v4`]*specifier*, with `d i u o x X a A e E f F g G`, `lu lx ld` and `ul`
(another name for `lx`) for 64-bit ints, `p` for a `PhysicalStorageBuffer` pointer, and `%%`. 8 and 16-bit values and 64-bit
floats use the normal specifiers, and booleans print as `0` or `1`. For every specifier that matches its argument, the
text is the same as the Validation Layers print (checked for GLSL, Slang and HLSL, see Testing).

Where they differ, in cases the Validation Layers report as a mistake:

| | Validation Layers | shader_printf |
|---|---|---|
| A 64-bit argument without `l`, or a 32-bit one with it | warns, and reads the wrong number of words | uses the argument's real size |
| A vector size that doesn't match the argument | error or warning | prints every component of the argument |
| `%s`, `%c`, `%*d`, or a `%` at the end | error, the printf is skipped | printed as written |
| A string argument (glslang passes one for `debugPrintfEXT("%s", "text")`), or an argument a specifier uses that isn't a bool, int or float scalar or vector or a pointer | error, the printf is skipped | removed when patching, with a warning |
| A width or precision over 100 | as written | 100 (the same cap as `shader_abort_message`) |
| Fewer arguments than specifiers | error, the printf is skipped | `<missing arg>` |
| `%p` | the C library's `%p` | `0x` and hex on every platform |
| `-`, `+`, ` ` and `#` flags | not supported | work like C (except `#` with `d i u`, which C leaves undefined) |

## How it works

Every `OpExtInst %void %DebugPrintf 1 %format args...` becomes an `OpFunctionCall` of a function made for that printf,
with the same arguments. The function is

```
amount = requestedSize <= capacity ? record_size : 0
offset = atomicAdd(requestedSize, amount)        (relaxed, Device scope, QueueFamily with the Vulkan memory model)
if (offset <= capacity - record_size) {          (capacity - record_size is a constant)
    store uint[record_size / 4]{payload_size, 0, format string, args...} at messages + offset
    atomicMax(messageDataSize, offset + record_size)
}
```

The check isn't `offset + record_size <= capacity`: invocations that all read `requestedSize` before any of them adds to
it each add a record, so `requestedSize` can go past the capacity by many records, and the sum can wrap. A module whose
id bound would go past 0x3FFFFF (the SPIR-V limit) isn't patched.

The `if` being in a function of its own is what lets the call go anywhere a printf can be, with no change to the
caller's control flow: in a loop header after its `OpPhi`s, in a continue construct, or in a function that is called from
a continue construct. The shader carries on after the printf.

The buffer is the 8 byte `ShaderPrintfHeader` followed by the messages. Each message is a `uint64` size and a payload,
starting at a multiple of 8. The payload is the format string, null-terminated and padded to 4 bytes, then each
argument's components as 32-bit words, and 64-bit ones as two words (low first, at a multiple of 8 in the payload). This
is the layout of an abort message (see [`shader_abort_message`](../AGENTS.md#shader_abort_message)), so
`shader_abort_message.c` can read it too. The format string written is rewritten when patching so the reader needs no
types: each specifier gets the vector size and the `l` of the argument it prints. Its bytes are constants in the
shader, so the only work at runtime is the arguments.

| Argument | Into its word(s) |
|---|---|
| 32-bit int or float | `OpBitcast` to `uint` |
| 64-bit int or float | `OpBitcast` to `uvec2` |
| 8 or 16-bit int | `OpSConvert` to `uint` for a signed int printed with `%d` / `%i`, else `OpUConvert`. The same text as the Validation Layers |
| 16-bit (or 8-bit) float | `OpFConvert` to `float`, then `OpBitcast` |
| bool | `OpSelect` 1 or 0 |
| `PhysicalStorageBuffer` pointer | `OpBitcast` to `uvec2` before the call (a pointer parameter would need `Aliased` or `Restrict`) |
| a vector | each component as above |

Arguments after the last specifier aren't passed or written, so they can be of any type (except a string, see below).

What else changes in the module:

| In the SPIR-V | After |
|---|---|
| `OpExtInstImport "NonSemantic.DebugPrintf"` | removed, with any `OpName` or decoration on it |
| `OpExtension "SPV_KHR_non_semantic_info"` | removed, unless another `NonSemantic.*` import is left (`NonSemantic.Shader.DebugInfo`) |
| `OpString` of the format | left, it is debug info |
| `OpMemoryModel Logical` | `PhysicalStorageBuffer64` |
| | `PhysicalStorageBufferAddresses` added, and `SPV_KHR_physical_storage_buffer` before SPIR-V 1.5 (also when the module has `SPV_EXT_physical_storage_buffer`, which isn't enough for the `OpBitcast` to a pointer) |
| | `uint`, `bool`, `uvec2` and `float` added if the module doesn't have them (a second one of the same type isn't allowed), and an `OpTypeFunction` for each function, the module's own if it has a match |

No global variable is added, so no `OpEntryPoint` interface changes, and nothing needs `Int64`: the 64-bit address math is
done in two 32-bit halves with `OpIAddCarry`. Uint constants are shared, except the buffer address ones, so the output
size doesn't depend on the address. The `ArrayStride` decorations go after the last annotation, before the first
instruction of the types section (which can be an extension's, like `OpTypeRayQueryKHR`). The output is the same
whichever compiler built the library.

There is no table of which opcodes have a Result Type. An instruction is taken to define its second operand when its
first is a type, which holds for everything in the types section and in a function (the decorations that also start
with a type come before any type is defined). Only the first definition of an `<id>` is kept, since a definition comes
before its uses.

A printf that can't be written is removed (its `OpExtInst` goes, the rest of the module is still patched), and the
warning callback, if one was given, gets a line that names its format string and says why: an argument that is a string
(wherever it is), an argument a specifier uses that isn't a scalar or vector of bool, int or float or a
`PhysicalStorageBuffer` pointer (structs, matrices, arrays), or a record too big for one `OpCompositeConstruct` (a format
string of about 250 KB). If every printf is removed, nothing else is added to the module either.

Patching fails (`false` / `NULL`) for a module it can't read, a buffer address that isn't a multiple of 8 or a size
outside 16 bytes to 1 GiB, an output buffer that is too small, out of memory, and what it doesn't handle: Kernel
addressing, a printf outside a function, and more than 4 `NonSemantic.DebugPrintf` imports.

## Testing

In the `ShaderAbortToolsTest` repo (`printf/run.sh`). 20 cases run on lavapipe (Mesa 27.0.0-devel `3ae7f8c861`), with
`VK_LAYER_KHRONOS_validation` (SDK 1.4.357.0) on and silent, and every patched module passes `spirv-val` with the default
flags:

* glslang (`77380f9e`) at SPIR-V 1.3, 1.5 and 1.6, with `-gVS` debug info, and after `spirv-opt -O` (which inlines printfs into
  loop headers and continue blocks); Slang 2026.13.1; DXC from SDK 1.4.357.0; and hand-written SPIR-V (a printf after an
  `OpPhi` in a loop header and in a continue block, `%p`, the Vulkan memory model, none of the needed types in the module,
  argument count mismatches, a spec constant argument).
* Every specifier, 8/16/32/64-bit ints and floats, vectors of each, bools, flags, width and precision.
* Compute, vertex and fragment shaders. Values written after the printfs show the shader carried on.
* A buffer too small for all the messages: only whole messages, and nothing written past the end.
* `VVL=1 ./run.sh` runs each original shader with the Validation Layers' Debug Printf, and checks it prints exactly the
  same text. That is 17 of the 19 runtime cases: not the buffer-full one, or the one with deliberate mistakes.
* A fuzz test of the patcher (mutated modules that still pass `spirv-val`) and of the reader (corrupt buffers) under
  ASan and UBSan.

Also run on RADV (Mesa 27.0.0-devel `4fee582ed1`, AMD Radeon 780M) with `VVL=1`: every case passes and prints the same as
VVL's Debug Printf. `control_flow/` in the tests repo runs generated programs with printfs in nested loops, switches,
loop conditions and helpers, compiled 5 ways (glslang, `-gVS`, `spirv-opt -O`, `-Os`, Slang), against the same program
run in Python: 60 programs pass on RADV.

`demo/` in the tests repo is a small engine with GLSL, Slang and HLSL shaders (compute, vertex and fragment, `%hf`,
`%p`) built with the compilers of SDK 1.4.370.0, with 2 and 3 frames in flight. On lavapipe and RADV (Mesa
27.0.0-devel `4fee582ed1`) its printfs print the same text as VVL's Debug Printf, every frame gets its own messages, and
patching on 16 threads at once gives the same bytes as on one, under TSan.

Also run on Windows 11, built with MSVC 2022 and clang (Vulkan SDK 1.4.370.0), on NVIDIA 621.73 (RTX 4060 Laptop) and
the AMD proprietary driver 23.20.60.05 (Radeon 780M): the runtime cases with `VVL=1` print the same as VVL's Debug
Printf, and `control_flow/` and `demo/` (built with MSVC, under ASan) pass. What fails there fails with VVL's Debug
Printf or with no tool too (driver compiler bugs), apart from the AMD helper invocation store above. The patched module
is the same, byte for byte, built with MSVC (`/O2`, `/Od`, as C++) or with clang.
