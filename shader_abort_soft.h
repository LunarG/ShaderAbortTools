// SPDX-FileCopyrightText: 2026 Spencer Fricke spencer@lunarg.com
// SPDX-License-Identifier: MIT

#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <vulkan/vulkan_core.h>  // VkDeviceAddress, VkDeviceSize

#include "shader_abort_message.h"  // the messages are read with it

#ifdef __cplusplus
extern "C" {
#endif

// The buffer starts with this header. The messages follow it, in the same [size, payload] format as
// VkDeviceFaultShaderAbortMessageInfoKHR::pMessageData.
typedef struct ShaderAbortSoftHeader {
    uint32_t requestedSize;    // bytes the aborts reserved, more than messageDataSize if a message didn't fit
    uint32_t messageDataSize;  // bytes of whole messages written after the header
} ShaderAbortSoftHeader;

#define SHADER_ABORT_SOFT_HEADER_SIZE 8

typedef enum ShaderAbortSoftResult {
    SHADER_ABORT_SOFT_SUCCESS = 0,
    SHADER_ABORT_SOFT_ERROR_UNSUPPORTED = -2,  // something this doesn't handle, see the README
    SHADER_ABORT_SOFT_ERROR_BAD_BUFFER = -3,   // bufferAddress isn't a multiple of 8 (or 0 with pOutCode), bufferSize out of range
    SHADER_ABORT_SOFT_ERROR_OUTPUT_SIZE = -4,  // *pOutCodeSize is smaller than the output
    SHADER_ABORT_SOFT_ERROR_OUT_OF_MEMORY = -5,
} ShaderAbortSoftResult;

/**
 * Rewrites every OpAbortKHR so that, instead of losing the device, it writes its message into a buffer and the
 * invocation returns. The device doesn't need VK_KHR_shader_abort, it needs bufferDeviceAddress (see the README for
 * the other features the output can need).
 *
 * Call it twice, like a Vulkan enumerate: with pOutCode NULL to get the size, then with a buffer that big.
 * A module with no OpAbortKHR is copied as is, except that the AbortKHR and ConstantDataKHR capabilities and
 * extensions are still removed (spirv-opt can remove every abort and leave them).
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
 */
ShaderAbortSoftResult shader_abort_soft_patch(const uint32_t* pCode, size_t codeSize, VkDeviceAddress bufferAddress,
                                              VkDeviceSize bufferSize, uint32_t* pOutCode, size_t* pOutCodeSize);

/**
 * Formats every message in the buffer with shader_abort_message.c, in the order they were written, and calls pCallback
 * with the text of each. Nothing is removed from the buffer, use shader_abort_soft_reset() for that.
 *
 * To read them some other way: the buffer is a ShaderAbortSoftHeader, then messageDataSize bytes of messages in the
 * pMessageData format (never more than bufferSize - SHADER_ABORT_SOFT_HEADER_SIZE, unless the memory is corrupt).
 *
 * @param pBuffer The buffer's memory (mapped, or a copy of it), after the GPU work is done and visible to the host
 * @param bufferSize The bufferSize given to shader_abort_soft_patch()
 * @param pCallback Called once per message, can be NULL
 * @param pUserData Passed to pCallback as is
 * @return false if the buffer filled up and some messages were dropped. Check it even when no message was read: a
 *         message bigger than the whole buffer is never written, and neither is any after it.
 */
bool shader_abort_soft_read_messages(const void* pBuffer, VkDeviceSize bufferSize, ShaderAbortMessageCallback pCallback,
                                     void* pUserData);

/**
 * Empties the buffer by zeroing the header. From the GPU, vkCmdFillBuffer(cb, buffer, 0, SHADER_ABORT_SOFT_HEADER_SIZE, 0)
 * does the same. Do it once before the buffer is first used.
 */
void shader_abort_soft_reset(void* pBuffer);

#ifdef __cplusplus
}
#endif
