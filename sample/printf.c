// SPDX-FileCopyrightText: 2026 Spencer Fricke spencer@lunarg.com
// SPDX-License-Identifier: MIT

// debugPrintfEXT() / printf() in a shader, with no layer. shader_printf_patch_alloc() rewrites the SPIR-V before
// vkCreateShaderModule, so each printf writes its message to a buffer the app owns, and the shader keeps running.
// After the GPU is done, shader_printf_read_messages() hands each message to a callback. Here the callback passes it to
// vkSubmitDebugUtilsMessageEXT, so it shows up in the same debug messenger as everything else (and not on stdout, which
// a Windows GUI app doesn't have).
//
// The numbered comments are the printf steps. Everything else (command line, device, pipeline) is in util.h.

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <vulkan/vulkan.h>

#include "printf/shader_printf.h"
#include "util.h"

// Each message here is under 64 bytes, so this holds about 1000 of them
static const VkDeviceSize kPrintfBufferSize = 64 * 1024;

typedef struct MessageContext {
    VkInstance instance;
    PFN_vkSubmitDebugUtilsMessageEXT submit;  // NULL if VK_EXT_debug_utils isn't there
} MessageContext;

static void send_message(const MessageContext* pContext, VkDebugUtilsMessageSeverityFlagBitsEXT severity, const char* pText) {
    if (pContext->submit == NULL) {
        printf("[shader_printf] %s\n", pText);
        return;
    }
    VkDebugUtilsMessengerCallbackDataEXT data = {
        .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CALLBACK_DATA_EXT, .pMessageIdName = "shader_printf", .pMessage = pText};
    pContext->submit(pContext->instance, severity, VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT, &data);
}

// Called by shader_printf_read_messages() once per message
static void on_shader_message(const char* pText, void* pUserData) {
    send_message((const MessageContext*)pUserData, VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT, pText);
}

// Called by shader_printf_patch_alloc() for each printf it couldn't write and removed (a "%s" with a string, ...)
static void on_patch_warning(const char* pText, void* pUserData) {
    send_message((const MessageContext*)pUserData, VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT, pText);
}

int main(int argc, char** argv) {
    Options options;
    if (!parse_options(argc, argv, NULL, 0, NULL, &options)) {
        print_usage(argv[0], NULL, 0, NULL);
        return 1;
    }
    size_t code_size = 0;
    uint32_t* pCode = load_spirv(&options, "printf", &code_size);

    // VK_EXT_debug_utils is only used to route the messages to the app's messenger, it isn't needed by shader_printf
    Instance instance = create_instance("printf", 1);
    MessageContext context = {instance.instance, NULL};
    if (instance.messenger != VK_NULL_HANDLE) {
        context.submit =
            (PFN_vkSubmitDebugUtilsMessageEXT)vkGetInstanceProcAddr(instance.instance, "vkSubmitDebugUtilsMessageEXT");
    }

    VkPhysicalDeviceVulkan12Features supported;
    VkPhysicalDevice gpu = pick_bda_device(instance.instance, &options, &supported);
    if (gpu == VK_NULL_HANDLE) {
        printf("no device supports bufferDeviceAddress\n");
        return 1;
    }

    // The patched shader writes the messages through a buffer device address, so that is the only feature it needs.
    // A printf in a vertex or fragment shader doesn't need vertexPipelineStoresAndAtomics or fragmentStoresAndAtomics
    // either: those are about storage variables, and the writes go through a PhysicalStorageBuffer pointer.
    VkPhysicalDeviceVulkan12Features enabled = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
                                                .bufferDeviceAddress = VK_TRUE};
    uint32_t family;
    VkQueue queue;
    VkDevice device = create_device(gpu, &enabled, &family, &queue);

    // 1. The buffer the messages go to: it needs a device address, is host visible so it can be read with no copy, and
    //    lives as long as anything made from the patched shader. Start it empty.
    MappedBuffer printf_buffer = create_mapped_buffer(gpu, device, kPrintfBufferSize);
    shader_printf_reset(printf_buffer.pMapped);

    // 2. Rewrite the SPIR-V. shader_printf_patch() does the same into memory the app allocates, called twice (the first
    //    call gets the size). A printf it can't write is removed, and on_patch_warning() says which.
    size_t patched_size = 0;
    uint32_t* pPatched = shader_printf_patch_alloc(pCode, code_size, printf_buffer.address, kPrintfBufferSize, &patched_size,
                                                   on_patch_warning, &context);
    if (pPatched == NULL) {
        printf("shader_printf_patch_alloc failed\n");
        return 1;
    }

    // From here on the patched shader is used like any other
    ComputePipeline pipeline = create_compute_pipeline(device, pPatched, patched_size, sizeof(float));
    free(pPatched);
    Commands commands = create_commands(device, family);

    // Two frames, each with its own push constant
    for (int frame = 1; frame <= 2; ++frame) {
        VkCommandBufferBeginInfo begin_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        VK_CHECK(vkBeginCommandBuffer(commands.cb, &begin_info));
        vkCmdBindPipeline(commands.cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline.pipeline);
        const float scale = 0.5f * (float)frame;
        vkCmdPushConstants(commands.cb, pipeline.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(scale), &scale);
        vkCmdDispatch(commands.cb, 1, 1, 1);
        // 3. Make the shader's writes visible to the host. A fence alone doesn't do that.
        VkMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                   .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                                   .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
        vkCmdPipelineBarrier(commands.cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0, NULL,
                             0, NULL);
        VK_CHECK(vkEndCommandBuffer(commands.cb));
        submit_and_wait(device, queue, &commands);
        printf("frame %d:\n", frame);

        // 4. Hand every message to the debug messenger, then empty the buffer for the next frame
        if (!shader_printf_read_messages(printf_buffer.pMapped, kPrintfBufferSize, on_shader_message, &context)) {
            printf("(the buffer filled up, some messages were dropped)\n");
        }
        shader_printf_reset(printf_buffer.pMapped);
    }

    destroy_commands(device, &commands);
    destroy_compute_pipeline(device, &pipeline);
    destroy_mapped_buffer(device, &printf_buffer);
    vkDestroyDevice(device, NULL);
    destroy_instance(&instance);
    free(pCode);
    return 0;
}
