// SPDX-FileCopyrightText: 2026 Spencer Fricke spencer@lunarg.com
// SPDX-License-Identifier: MIT

#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <vulkan/vulkan_core.h>  // VkDeviceAddress, VkDeviceSize

#ifdef __cplusplus
extern "C" {
#endif

// The buffer starts with this header, the messages follow it
typedef struct ShaderPrintfHeader {
    uint32_t requestedSize;    // bytes the printfs reserved, more than messageDataSize if a message didn't fit
    uint32_t messageDataSize;  // bytes of whole messages written after the header
} ShaderPrintfHeader;

#define SHADER_PRINTF_HEADER_SIZE 8

/**
 * Called by shader_printf_read_messages() once per message, and by the patch functions once per printf they removed
 *
 * @param pText The null-terminated text, only valid during the callback
 * @param pUserData The pUserData that was given with the callback
 */
typedef void (*ShaderPrintfCallback)(const char* pText, void* pUserData);

/**
 * Rewrites every debugPrintfEXT() / printf() (NonSemantic.DebugPrintf) so it writes its message into a buffer, and the
 * shader carries on. The device needs bufferDeviceAddress (see the README for the other features the output can need),
 * and no layer.
 *
 * Call it twice, like a Vulkan enumerate: with pOutCode NULL to get the size, then with a buffer that big. Each call
 * does all the work, shader_printf_patch_alloc() does it once.
 * A module with no printf is copied as is.
 *
 * A printf that can't be written is removed and the rest of the module is still patched: one with a string argument
 * (glslang passes one for "%s"), with an argument a specifier uses that isn't a bool, int or float scalar or vector or
 * a PhysicalStorageBuffer pointer, or with a message too big for one instruction (about 250 KB).
 *
 * @param pCode Pointer to the input SPIR-V (same as VkShaderModuleCreateInfo::pCode)
 * @param codeSize Size of the input in bytes (same as VkShaderModuleCreateInfo::codeSize)
 * @param bufferAddress vkGetBufferDeviceAddress() of the buffer the messages go to, a multiple of 8. It is baked into
 *                      the output, so keep the buffer alive as long as anything made from the output is used. The
 *                      size doesn't depend on it, so the size call can pass 0
 * @param bufferSize Size of that buffer in bytes, header included. At least 16, at most 1 GiB. Make it bigger than the
 *                   biggest message: one that can never fit still counts in requestedSize, so every message after it is
 *                   dropped too, until the buffer is reset
 * @param pOutCode NULL to get the size, else where the output goes (must not overlap pCode)
 * @param pOutCodeSize In: size of pOutCode in bytes. Out: size of the output in bytes
 * @param pWarningCallback Optional (NULL). Called with a warning for each printf removed, which says which one and why.
 *                         Only on the call that writes pOutCode, not the size call
 * @param pUserData Passed to pWarningCallback as is
 * @return false if the module has something this doesn't handle (see the README), the buffer is out of range,
 *         *pOutCodeSize is too small, or out of memory
 */
bool shader_printf_patch(const uint32_t* pCode, size_t codeSize, VkDeviceAddress bufferAddress, VkDeviceSize bufferSize,
                         uint32_t* pOutCode, size_t* pOutCodeSize, ShaderPrintfCallback pWarningCallback, void* pUserData);

/**
 * The same as shader_printf_patch(), in one pass: the output is allocated here, free() it when done.
 *
 * @param pOutCodeSize Out: size of the output in bytes
 * @param pWarningCallback Optional (NULL). Called with a warning for each printf removed
 * @param pUserData Passed to pWarningCallback as is
 * @return The output, or NULL for the same reasons shader_printf_patch() returns false
 */
uint32_t* shader_printf_patch_alloc(const uint32_t* pCode, size_t codeSize, VkDeviceAddress bufferAddress, VkDeviceSize bufferSize,
                                    size_t* pOutCodeSize, ShaderPrintfCallback pWarningCallback, void* pUserData);

/**
 * Formats every message in the buffer and calls pCallback once for each, in the order the GPU wrote them.
 * Nothing is removed from the buffer, use shader_printf_reset() for that.
 *
 * @param pBuffer The buffer's memory (mapped, or a copy of it), after the GPU work is done and visible to the host
 * @param bufferSize The bufferSize given to shader_printf_patch()
 * @param pCallback Called with the text of each message
 * @param pUserData Passed to pCallback as is
 * @return false if the buffer filled up and some messages were dropped, true otherwise
 */
bool shader_printf_read_messages(const void* pBuffer, VkDeviceSize bufferSize, ShaderPrintfCallback pCallback, void* pUserData);

/**
 * Empties the buffer by zeroing the header. From the GPU, vkCmdFillBuffer(cb, buffer, 0, SHADER_PRINTF_HEADER_SIZE, 0)
 * does the same. Do it once before the buffer is first used.
 */
void shader_printf_reset(void* pBuffer);

#ifdef __cplusplus
}
#endif
