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
| Run a shader with abort on a device without the extension, and still get the messages | `shader_abort_soft.c`/`.h`, and `shader_abort_message.c`/`.h` that it reads them with |
| Keep the aborts in a shipped app without losing the device | `shader_abort_soft.c`/`.h`, and `shader_abort_message.c`/`.h` |
| Run a shader with abort on a device without the extension, messages not needed | `shader_abort_strip.c`/`.h` |
| Find the aborts in a SPIR-V module, or where each argument is in the payload | `shader_abort_reflect.c`/`.h` |
| Strip or reflect a `.spv` file from the command line | `sample/strip.c`, `sample/reflect.c` (`./strip shader.spv`, `./reflect shader.spv`) |
| Debug printf (`debugPrintfEXT` / `printf`) in a shipped app, without `VK_LAYER_KHRONOS_validation` | `printf/shader_printf.c`/`.h`, details in `printf/README.md` |
| A complete, working example of the whole flow | `sample/sample.c`, `sample/soft.c` for soft abort, `sample/printf.c` for printf |

Each `.c` file is its own translation unit (they share internal names): keep them out of a unity / jumbo build.

**The tools assume valid Vulkan and valid SPIR-V.** The input module passes `spirv-val` for the Vulkan environment it is
used with, and the API is called the way its header says (no NULL where a pointer is needed). Checking that is the job of
SPIRV-Tools and the Validation Layers, not of these files. When changing them:

* Don't add checks that only catch invalid input: a SPIR-V magic or header check (`is_spirv()`), instruction word counts
  that are 0 or run past the end, operands missing from an instruction, `<id>`s past the bound, loops of types, or
  instructions outside where the SPIR-V logical layout puts them.
* Do handle what valid SPIR-V can hold that a tool doesn't support (`SHADER_ABORT_SOFT_ERROR_UNSUPPORTED`), limits
  the output can go past (the `<id>` bound, 65535-word instructions), and a type or value made by an instruction the
  file doesn't look up.
* Data the device wrote (`pMessageData`, the soft abort and printf buffers) is still bounds checked when read.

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
* **Known AMD Windows driver issue** (AMD proprietary 23.20.60.05 (LLPC), Radeon 780M, not re-checked on newer
  drivers): a fragment shader helper invocation's store through a `PhysicalStorageBuffer` pointer is not dropped, and
  its atomic doesn't reserve anything. A `debugPrintfEXT` in a fragment shader patched by `shader_printf` can then write
  a second copy of its message at offset 0, over the first messages, and the reader stops there. Adding
  `!gl_HelperInvocation` to the condition around the printf avoids it. Not seen with soft abort.
* **Soft abort and shader_printf with frames in flight:** the buffer address is baked into the patched SPIR-V, so every
  frame writes the same buffer. Reading and resetting it from the host races with the frame still running. At the end
  of each frame's command buffer, copy it into that frame's own host visible buffer, then `vkCmdFillBuffer` its 8 byte
  header to zero (README.md, "Frames in flight"). Check `shader_abort_soft_read_messages()`'s return value even when no
  message came back: a message bigger than the whole buffer is never written, but still counts in `requestedSize`, so
  every message after it is dropped too, until the reset. The buffer has to be bigger than the biggest message.
* **Compilers:** glslang from SDK 1.4.370.0 or newer (the SDK 1.4.357 one lays out abort strings and vector arguments
  wrongly). slangc warns that it upgraded the profile unless it is given `-capability spvAbort` (abort) or
  `-capability SPV_KHR_non_semantic_info` (printf).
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

### `shader_abort_soft`

* `shader_abort_soft_patch()` is called twice, like a Vulkan enumerate: `pOutCode` NULL gets the size. Sizes are in
  bytes. It allocates scratch memory while it runs and frees it before returning. No global state.
* The buffer address and size are constants in the output. `bufferAddress` must be a multiple of 8 (the size call can
  pass 0), `bufferSize` between 16 bytes and 1 GiB.
* `shader_abort_soft.h` and `printf/shader_printf.h` include `vulkan_core.h` on purpose, so an app can pass its
  `VkDeviceAddress` without a cast. Don't change them back to `uint64_t`.
* A module with no `OpAbortKHR` is copied as is, unless it still declares `AbortKHR`, `ConstantDataKHR` or their
  extensions, or has an `OpConstantDataKHR` (`spirv-opt` can remove every abort and leave them). Those are removed or
  converted as in the table below, and nothing else changes.
* An output past 1 GiB (2^28 words) returns `SHADER_ABORT_SOFT_ERROR_UNSUPPORTED`, so its size fits a 32-bit `size_t`.
* A Message Type array with no `ArrayStride` (the strings from the glslang in SDK 1.4.357) is not valid SPIR-V:
  SPV_KHR_abort requires an explicit layout, and the output fails `spirv-val`.

The buffer is an 8 byte `ShaderAbortSoftHeader` followed by the messages, in the same `[uint64 size, payload]` format
as `pMessageData`. Each `OpAbortKHR` becomes:

```
first = !flag; flag = true                       (only if a function that may abort is called)
amount = requestedSize <= capacity && first ? record_size : 0
offset = atomicAdd(requestedSize, amount)        (relaxed, Device scope, QueueFamily with the Vulkan memory model)
if (offset <= capacity - record_size && first) { (capacity - record_size is a constant)
    store uint[record_size / 4]{payload_size, 0, payload words...} at messages + offset
    atomicMax(messageDataSize, offset + record_size)
}
return                                           (OpReturnValue of a zero in a non-void function, OpKill or
                                                  OpTerminateInvocation in a fragment entry point)
```

* The check isn't `offset + record_size <= capacity`: invocations that all read `requestedSize` before any of them adds
  to it each add a record, so `requestedSize` can go past the capacity by many records, and the sum can wrap.
* The flag check at the start of a block goes after its `OpPhi`s, line and debug info instructions, and before a
  `debugPrintf` unless an `OpPhi` comes after it, so an invocation that aborted doesn't print.
* `first` is only there with the flag. An invocation that aborted inside a continue construct keeps going to the end of
  it (see below), and may reach a second abort: only its first message is reported, as with a real abort.
* A record bigger than the capacity is only counted (no compare, no store, no record constants), so the output size
  can depend on `bufferSize`, not on `bufferAddress`.
* In a function that is only the entry point of `Fragment` entry points, the return is `OpTerminateInvocation`
  (SPIR-V 1.6, or with `SPV_KHR_terminate_invocation` declared) or `OpKill`. An aborted fragment is discarded, so a
  shader that writes `FragDepth` or `FragStencilRefEXT` on every other path still follows
  VUID-VkPipelineShaderStageCreateInfo-stage-06685 / 06686.

`record_size` is `8 + payload`, rounded up to 8. The whole record is one `OpStore` of a `uint` array (`ArrayStride 4`),
so the device needs no 8/16-bit storage features and no `scalarBlockLayout`. SPIRV-Cross can't translate that store to
MSL, so the output doesn't run on MoltenVK; on Apple, KosmicKrisp is the target. Bits known when patching (the format
string, constants, `OpConstantNull`, an `OpUndef` taken as 0) are folded into `OpConstant` words, so a mostly-constant
message costs little. A value only known at runtime is pulled out with `OpCompositeExtract` (following
`OpCompositeConstruct` and `OpConstantComposite` while they map one constituent to one member), then:

| Value | Into its word(s) |
|---|---|
| 32-bit | `OpBitcast` to `uint` |
| 64-bit | `OpBitcast` to `uvec2`, low word first |
| `PhysicalStorageBuffer` pointer (a buffer reference: glslang puts the pointer itself in the message, for `%p`) | its 64-bit address, the same as a 64-bit value |
| 8 or 16-bit | repeated into a 32-bit vector of its own type (`u8vec4(x, x, x, x)`), `OpBitcast` to `uint`, `OpBitFieldInsert` at its byte offset. Works for float16, bfloat16 and float8 too, which may have no same-size int type to bitcast to |

An `OpSpecConstant` is read at runtime, as it can be specialized after patching. The vector types are the module's own
if it has them (a second `OpTypeVector` of the same type isn't allowed). Uint constants are shared, except the buffer
address ones, so the output size doesn't depend on the address. The pointers are made by adding the offset to the address in two
32-bit halves (`OpIAddCarry`) and `OpBitcast` of a `uvec2`, which is allowed from SPIR-V 1.5 or with
`SPV_KHR_physical_storage_buffer`. Only messages that fit are written, and they are reserved in order, so every byte up
to `messageDataSize` is a whole message. `requestedSize` stops growing once it is past the capacity, apart from the
invocations that read it before then (a wrap around needs about (2^32 - capacity) / record_size of them at once),
and is bigger than `messageDataSize` whenever a message was dropped.

What else it changes:

| In the SPIR-V | After |
|---|---|
| `OpCapability AbortKHR` / `ConstantDataKHR`, `OpExtension "SPV_KHR_abort"` / `"SPV_KHR_constant_data"` | removed |
| `OpConstantDataKHR` / `OpSpecConstantDataKHR` | `OpConstantComposite` of `OpConstant`s (same type and `<id>`), so it doesn't need `ConstantDataKHR` |
| `UTFEncodedKHR`, and `SpecId` on an `OpSpecConstantDataKHR` | removed, as in strip |
| `OpMemoryModel Logical` | `PhysicalStorageBuffer64` |
| | `PhysicalStorageBufferAddresses` added (and `SPV_KHR_physical_storage_buffer` before SPIR-V 1.5) |
| `OpFunctionCall` of a function that may abort | followed by `if (flag) return`, which splits the block. An `OpPhi` that named the block names the last piece |
| A loop header with such a call | the `OpLoopMerge` stays in the header, the rest of the block moves to a new block |
| A loop with such a call in its continue construct, and one branch to its continue target (no `continue` statement) | gets a new continue target that only branches back to the header. The old continue construct is then the end of the loop body, so its calls are checked like any other. A loop that is its own continue target (one block) is one of these |
| `OpLine`, `DebugScope`, `DebugLine` (`NonSemantic.Shader.DebugInfo.100` or `.102`) in a split block | written again at the start of each new piece, as they end with the block |
| `OpSampledImage` before such a call, used after it | written again (new `<id>`) in each piece, as its result has to be used in its own block |
| A call left in a continue construct (the loop has `continue` statements) | no check after it (a return isn't allowed in a continue construct). The outermost loop whose continue construct it is in checks at the start of its header's next block, and of its merge block, as `do { } while (f())` can leave the loop right after the call |
| A function that may abort and returns a value | after an abort it returns an `OpConstantNull` of its return type (an `OpUndef` if the type has a pointer or an opaque type), so a caller in a continue construct branches and indexes with a defined value |

The flag is a `Private bool`. From SPIR-V 1.4 it is added to the interface of every `OpEntryPoint`. The decorations it
adds go after the last annotation, before the first instruction of the types section (which can be an extension's,
like `OpTypeRayQueryKHR`). `shader_printf` does the same. The output doesn't depend on the compiler it was built with.

`SHADER_ABORT_SOFT_ERROR_UNSUPPORTED` comes back for: Kernel addressing, a Message Type it can't size (a bool or a
logical pointer in it, which can't be in an explicitly laid out type anyway, or a type from an extension), a struct or
array Message made by an instruction it doesn't look at (see `result_id_word()`), a runtime Message nested more than 19
deep, a 32 or 64-bit member at an offset that isn't a multiple of 4 (or 16-bit, of 2), a record that doesn't fit in one
instruction (about 256 KiB), an `OpConstantDataKHR` of more than 65532 elements, more than 16 `OpSampledImage`s live
across a split in one block, an id bound past 0x3FFFFF after the new ids, and an `OpEntryPoint` of 65535 words that the
flag has to be added to.

What it can't make defined (the input's own behavior, for a real abort too, but soft makes it a return that the rest of
the program keeps running past):

* An abort before an `OpControlBarrier` the rest of the workgroup reaches is undefined behavior (SPIR-V: every
  invocation has to execute the same dynamic instance of the barrier). On lavapipe, once a 16-lane group has all
  returned, the rest of the workgroup doesn't get past the barrier and writes nothing; one aborted invocation is fine
  there (runtime tests `barrier_one`, `barrier_low16`). Mesa notes Intel Gfx125 and older hang when a barrier follows
  exited subgroups (Mesa commit 46e5f2695f5); ANV works around it by default.
* Task shader: a return before `OpEmitMeshTasksEXT` is undefined. Mesh shader: a return before
  `OpSetMeshOutputsEXT` leaves the output counts undefined.
* Any-hit shader: a return accepts the hit (it isn't `OpIgnoreIntersectionKHR`).
* A call left in a continue construct isn't followed by a check, so an invocation that aborted there runs to the end of
  the continue construct (no second message, see `first` above, and a zero for what the call returned) and returns at
  the start of the loop header or of the merge block, whichever it goes to.
* Only `OpFunctionCall` is seen as a call. A function reached another way (`OpCooperativeMatrixPerElementOpNV` and the
  other cooperative matrix callbacks) that aborts returns to its caller, which keeps going.
* Stores and atomics through a `PhysicalStorageBuffer` pointer don't need `vertexPipelineStoresAndAtomics` or
  `fragmentStoresAndAtomics` (VUIDs 06340 / 06341 are about storage variables). Tested on lavapipe with both off.

Tested: every patched module passes `spirv-val`, for the glslang (`77380f9e`) and Slang
sample shaders, glslang at SPIR-V 1.3 and 1.5, and hand-written modules (Vulkan memory model, 16-bit and 64-bit
members, `OpSpecConstantDataKHR`, nested calls, calls in loop headers that end in `OpBranch` or `OpBranchConditional`,
calls in continue blocks, two entry points, single-block loops, `-gVS` debug info, `OpSampledImage` across a call,
with `shader_printf` before or after). `sample/soft` runs every sample with both shaders on lavapipe
and on ANV (Intel Meteor Lake), Mesa 27.0.0-devel `3ae7f8c861`, with no errors from `VK_LAYER_KHRONOS_validation`
(SDK 1.4.357.0). A runtime test on both drivers checked that an abort in a helper function and in a `for` loop increment
stops the invocation. A runtime suite (8, 16, 32 and 64-bit ints and floats, scalars, vectors, matrices, nested structs
and arrays, from glslang, Slang and hand-written SPIR-V) checks every byte of the messages on both drivers, with only
`bufferDeviceAddress` turned on. `demo/` in the tests repo (a small engine: GLSL, Slang and HLSL shaders built with
the SDK 1.4.370.0 compilers, 2 and 3 frames in flight, debug info and `spirv-opt -O` builds) reports every injected
abort in the frame it happened on lavapipe and RADV (Mesa 27.0.0-devel `4fee582ed1`), with sync validation clean. One
of them reports a buffer reference, which matches the address `shader_printf` prints for it, also on the mock ICD.
Buffer references alone, in arrays and in structs are checked by value by the runtime suite (`glsl_pointer`) on
lavapipe, RADV and the mock ICD. The output is the same built with GCC or Clang, and on Windows with MSVC 2022
(`/O2`, `/Od`, and as C++) and clang: byte for byte, for soft and `shader_printf`, on 122 modules.

Also run on RADV (Mesa 27.0.0-devel `4fee582ed1`, AMD Radeon 780M) and lavapipe (same Mesa): the runtime suite (except
the barrier cases, which are undefined behavior), and `control_flow/` in the tests repo. That one generates programs with
helper functions, nested loops, switches, `break`, `continue`, early returns and aborts everywhere, runs each one
in Python to know which invocations must stop where, and checks the results of every invocation and every message.
Each program is compiled by glslang, glslang `-gVS`, `spirv-opt -O` and `-Os` (which put calls in loop headers and
continue constructs), and Slang. 60 programs, all 5 builds, pass on RADV. The code before the `do-while` fix
failed 19 of them.

On Windows 11 (MSVC 2022 and clang, Vulkan SDK 1.4.370.0), with NVIDIA 621.73 (RTX 4060 Laptop) and the AMD
proprietary driver 23.20.60.05 (Radeon 780M, no `VK_KHR_shader_abort`): the runtime suite (except the barrier cases),
the samples, `demo/` (built with MSVC, under ASan) and `control_flow/` (60 programs) pass. What is left fails with no
tool too (a compiler crash on NVIDIA, wrong values from AMD's compiler), apart from the AMD helper invocation store
under "Known AMD Windows driver issue". They are written up in `vendors/` in the tests repo.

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
  glslang `e2e8c812` (built from source), which gives the same SPIR-V as the glslang in SDK 1.4.370.0, `printf_slang.spv`
  with Slang 2026.21 and `samples_slang.spv` with Slang 2026.23.1 (SDK 1.4.370.0).
* The `large` sample was not run to the end: the Mesa build tried (`6384fd60378`) crashes in `radv_GetDeviceFaultDebugInfoKHR`, which copies `messageDataSize` bytes without looking at the buffer size, so the `VK_INCOMPLETE` path is untested. The other samples, with both shaders, have been run on RADV (Mesa 27.0.0-devel, AMD Radeon 780M) with no errors from
  `VK_LAYER_KHRONOS_validation` (Vulkan SDK 1.4.357.1). RADV reports every abort, so `multiple` prints all 4 messages.
* `util.h` has everything that isn't about the tools: command line, `.spv` loading, device selection, and the usual
  Vulkan objects (device, mapped buffer with a device address, compute pipeline, command buffer). `sample.c`, `soft.c`
  and `printf.c` have only the tool steps (numbered comments in `soft.c` and `printf.c`) and the dispatch.
* `soft.c` turns on `bufferDeviceAddress` and `shaderInt8` (glslang's strings), and checks the patched shader's
  capabilities against them. `printf.c` uses `shader_printf_patch_alloc()`, the one-pass version, and sends its
  warnings (a printf it removed) to the debug messenger as `WARNING`.
