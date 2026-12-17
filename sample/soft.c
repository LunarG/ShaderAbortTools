// SPDX-FileCopyrightText: 2026 Spencer Fricke spencer@lunarg.com
// SPDX-License-Identifier: MIT

// The same shaders as sample.c, rewritten with shader_abort_soft_patch() before vkCreateShaderModule. An abort writes
// its message to a buffer and returns, so the device is not lost and doesn't need VK_KHR_shader_abort.
// shader_abort_soft_read_messages() formats the messages with the same shader_abort_message.c code as sample.c.
//
// The numbered comments are the soft abort steps. Everything else (command line, device, pipeline) is in util.h.

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <vulkan/vulkan.h>

#include "shader_abort_soft.h"
#include "util.h"

// In the order of the Sample enum in sample.c, which is what the shaders switch on
static const SampleInfo kSamples[] = {
    {"basic", "a message with no arguments"},
    {"format", "a printf style message, with arguments from push constants"},
    {"types", "vectors, signed, hex, width and precision"},
    {"multiple", "4 invocations abort"},
    {"each", "the same shader as 'multiple'"},
    {"assert", "SHADER_ASSERT_LINE from shader_abort.glsl / .slang, fails in 4 invocations"},
    {"large", "4096 invocations abort, more messages than the buffer holds"},
};
static const size_t kSampleCount = sizeof(kSamples) / sizeof(kSamples[0]);
enum { kSampleLarge = 6 };

// Room for a few hundred messages. 'large' asks for about 160 KiB, so most of its messages are dropped.
static const VkDeviceSize kAbortBufferSize = 64 * 1024;

// Returns NULL if the device has what the patched shader declares, else the missing feature
static const char* missing_feature(const VkPhysicalDeviceVulkan12Features* pEnabled, const uint32_t* pCode, size_t codeSize) {
    const uint32_t kCapabilityInt8 = 39;
    if (!pEnabled->bufferDeviceAddress) return "bufferDeviceAddress";
    if (has_capability(pCode, codeSize, kCapabilityInt8) && !pEnabled->shaderInt8) return "shaderInt8";
    return NULL;
}

// Many invocations usually hit the same abort, so a repeat of the message before it is only counted
typedef struct MessageLog {
    char* pPrevious;
    size_t count;
    size_t repeats;
} MessageLog;

static void print_repeats(MessageLog* pLog) {
    if (pLog->repeats > 0) {
        printf("  (repeated %zu more times)\n", pLog->repeats);
    }
    pLog->repeats = 0;
}

static void on_message(const char* pText, void* pUserData) {
    MessageLog* pLog = (MessageLog*)pUserData;
    pLog->count++;
    if (pLog->pPrevious != NULL && strcmp(pText, pLog->pPrevious) == 0) {
        pLog->repeats++;
        return;
    }
    print_repeats(pLog);
    printf("shader abort: %s\n", pText);
    free(pLog->pPrevious);
    const size_t size = strlen(pText) + 1;
    pLog->pPrevious = (char*)malloc(size);
    if (pLog->pPrevious != NULL) {
        memcpy(pLog->pPrevious, pText, size);
    }
}

// Takes the place of vkGetDeviceFaultDebugInfoKHR after VK_ERROR_DEVICE_LOST
static void read_messages(const void* pMapped) {
    MessageLog log = {NULL, 0, 0};
    const bool complete = shader_abort_soft_read_messages(pMapped, kAbortBufferSize, on_message, &log);
    print_repeats(&log);
    free(log.pPrevious);
    if (!complete) {
        // Also when no message was read: one bigger than the whole buffer is only counted
        const ShaderAbortSoftHeader* pHeader = (const ShaderAbortSoftHeader*)pMapped;
        printf("(the buffer filled up: aborts asked for at least %" PRIu32 " bytes, %" PRIu32 " fit, the rest were dropped)\n",
               pHeader->requestedSize, pHeader->messageDataSize);
    } else if (log.count == 0) {
        printf("no shader aborted\n");
        return;
    }
    printf("(%zu message%s)\n", log.count, log.count == 1 ? "" : "s");
}

int main(int argc, char** argv) {
    Options options;
    if (!parse_options(argc, argv, kSamples, kSampleCount, NULL, &options)) {
        print_usage(argv[0], kSamples, kSampleCount, NULL);
        return 1;
    }
    size_t code_size = 0;
    uint32_t* pCode = load_spirv(&options, "samples", &code_size);

    Instance instance = create_instance("soft", 0);
    VkPhysicalDeviceVulkan12Features supported;
    VkPhysicalDevice gpu = pick_bda_device(instance.instance, &options, &supported);
    if (gpu == VK_NULL_HANDLE) {
        printf("no device supports bufferDeviceAddress\n");
        return 1;
    }

    // The patched shader writes the message through a buffer device address, as uints, so nothing else is needed for it.
    // glslang's strings are 8-bit ints, which the shader declared shaderInt8 for before patching.
    VkPhysicalDeviceVulkan12Features enabled = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
                                                .bufferDeviceAddress = VK_TRUE,
                                                .shaderInt8 = supported.shaderInt8};
    uint32_t family;
    VkQueue queue;
    VkDevice device = create_device(gpu, &enabled, &family, &queue);

    // 1. The buffer the messages go to: it needs a device address, is host visible so it can be read with no copy, and
    //    lives as long as anything made from the patched shader. Start it empty.
    MappedBuffer abort_buffer = create_mapped_buffer(gpu, device, kAbortBufferSize);
    shader_abort_soft_reset(abort_buffer.pMapped);

    // 2. Rewrite the SPIR-V. Called twice: the first call gets the size.
    size_t patched_size = 0;
    ShaderAbortSoftResult patch_result =
        shader_abort_soft_patch(pCode, code_size, abort_buffer.address, kAbortBufferSize, NULL, &patched_size);
    uint32_t* pPatched = patch_result == SHADER_ABORT_SOFT_SUCCESS ? (uint32_t*)malloc(patched_size) : NULL;
    if (pPatched != NULL) {
        patch_result = shader_abort_soft_patch(pCode, code_size, abort_buffer.address, kAbortBufferSize, pPatched, &patched_size);
    }
    if (patch_result != SHADER_ABORT_SOFT_SUCCESS) {
        printf("shader_abort_soft_patch failed: %d\n", (int)patch_result);
        return 1;
    }
    const char* pMissing = missing_feature(&enabled, pPatched, patched_size);
    if (pMissing != NULL) {
        printf("the patched shader needs %s, which the device doesn't support\n", pMissing);
        return 1;
    }

    // From here on the patched shader is used like any other, with the same push constants as sample.c
    typedef struct PushConstants {
        uint32_t sample_id;
        uint32_t index;
        uint32_t count;
        float value;
    } PushConstants;
    ComputePipeline pipeline = create_compute_pipeline(device, pPatched, patched_size, sizeof(PushConstants));
    free(pPatched);

    Commands commands = create_commands(device, family);
    VkCommandBufferBeginInfo begin_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    VK_CHECK(vkBeginCommandBuffer(commands.cb, &begin_info));
    vkCmdBindPipeline(commands.cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline.pipeline);
    PushConstants push = {(uint32_t)options.sample, 7, 4, 1.5f};
    vkCmdPushConstants(commands.cb, pipeline.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(PushConstants), &push);
    vkCmdDispatch(commands.cb, options.sample == kSampleLarge ? 64 : 1, 1, 1);
    // 3. Make the shader's writes visible to the host. A fence alone doesn't do that.
    VkMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                               .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                               .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(commands.cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0, NULL, 0,
                         NULL);
    VK_CHECK(vkEndCommandBuffer(commands.cb));

    // Submit twice on the same VkDevice: the first abort didn't lose it
    for (int run = 1; run <= 2; ++run) {
        submit_and_wait(device, queue, &commands);
        printf("submit %d: VK_SUCCESS\n", run);
        // 4. Read the messages, then empty the buffer for the next submit
        read_messages(abort_buffer.pMapped);
        shader_abort_soft_reset(abort_buffer.pMapped);
    }

    destroy_commands(device, &commands);
    destroy_compute_pipeline(device, &pipeline);
    destroy_mapped_buffer(device, &abort_buffer);
    vkDestroyDevice(device, NULL);
    destroy_instance(&instance);
    free(pCode);
    return 0;
}
