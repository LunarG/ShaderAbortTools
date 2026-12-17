// SPDX-FileCopyrightText: 2026 Spencer Fricke spencer@lunarg.com
// SPDX-License-Identifier: MIT

// The parts of the samples that have nothing to do with the tools: command line, loading the .spv, choosing a device,
// and the usual Vulkan objects. sample.c, soft.c and printf.c are left with what the tools need.
// Header only. Everything is static inline, so a sample that doesn't use a function gets no warning for it.
#ifndef SAMPLES_UTIL_H
#define SAMPLES_UTIL_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <vulkan/vulkan.h>

#ifndef SAMPLES_SPV_DIR
#define SAMPLES_SPV_DIR "shaders"
#endif

#define VK_CHECK(call)                                                                                       \
    do {                                                                                                     \
        VkResult result_ = (call);                                                                           \
        if (result_ != VK_SUCCESS) {                                                                         \
            fprintf(stderr, "%s:%d: %s failed with VkResult %d\n", __FILE__, __LINE__, #call, (int)result_); \
            exit(1);                                                                                         \
        }                                                                                                    \
    } while (0)

// ---------------------------------------------------------------------------------------------------------------------
// Command line

typedef struct SampleInfo {
    const char* name;
    const char* description;
} SampleInfo;

typedef struct Options {
    size_t sample;  // into the SampleInfo list, the first one is the default
    const char* lang;
    const char* spv_dir;
    int device_index;  // -1 picks the first one that has what the sample needs
} Options;

// pNote is printed at the end, can be NULL
static inline void print_usage(const char* program, const SampleInfo* pSamples, size_t sampleCount, const char* pNote) {
    printf("usage: %s%s [options]\n", program, sampleCount > 0 ? " [sample]" : "");
    if (sampleCount > 0) {
        printf("\nsamples:\n");
    }
    for (size_t i = 0; i < sampleCount; ++i) {
        printf("  %-10s %s%s\n", pSamples[i].name, pSamples[i].description, i == 0 ? " (default)" : "");
    }
    printf(
        "\noptions:\n"
        "  --lang glsl|slang   which compiled shader to use (default glsl)\n"
        "  --device N          use physical device N\n"
        "  --spv-dir DIR       where the .spv files are (default %s)\n"
        "  --help              this\n",
        SAMPLES_SPV_DIR);
    if (pNote != NULL) {
        printf("\n%s\n", pNote);
    }
}

static inline int parse_options(int argc, char** argv, const SampleInfo* pSamples, size_t sampleCount, const char* pNote,
                                Options* pOptions) {
    pOptions->sample = 0;
    pOptions->lang = "glsl";
    pOptions->spv_dir = SAMPLES_SPV_DIR;
    pOptions->device_index = -1;

    for (int i = 1; i < argc; ++i) {
        const char* arg = argv[i];
        const char* next = (i + 1 < argc) ? argv[i + 1] : NULL;
        if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            print_usage(argv[0], pSamples, sampleCount, pNote);
            exit(0);

        } else if (next != NULL && strcmp(arg, "--lang") == 0) {
            pOptions->lang = next, i++;
        } else if (next != NULL && strcmp(arg, "--device") == 0) {
            pOptions->device_index = atoi(next), i++;
        } else if (next != NULL && strcmp(arg, "--spv-dir") == 0) {
            pOptions->spv_dir = next, i++;
        } else if (arg[0] != '-' && sampleCount > 0) {
            size_t s = 0;
            while (s < sampleCount && strcmp(pSamples[s].name, arg) != 0) s++;
            if (s == sampleCount) {
                fprintf(stderr, "unknown sample '%s'\n\n", arg);
                return 0;
            }
            pOptions->sample = s;
        } else {
            fprintf(stderr, "unknown or incomplete option '%s'\n\n", arg);
            return 0;
        }
    }
    if (strcmp(pOptions->lang, "glsl") != 0 && strcmp(pOptions->lang, "slang") != 0) {
        fprintf(stderr, "--lang must be glsl or slang\n\n");
        return 0;
    }
    return 1;
}

// Loads <spv_dir>/<pName>_<lang>.spv
static inline uint32_t* load_spirv(const Options* pOptions, const char* pName, size_t* pSize) {
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s_%s.spv", pOptions->spv_dir, pName, pOptions->lang);
    FILE* fp = fopen(path, "rb");
    if (fp == NULL) {
        fprintf(stderr, "can't open %s (use --spv-dir to say where the .spv files are)\n", path);
        exit(1);
    }
    fseek(fp, 0, SEEK_END);
    const long size = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    uint32_t* pCode = (size >= 20 && size % 4 == 0) ? (uint32_t*)malloc((size_t)size) : NULL;
    if (pCode == NULL || fread(pCode, 1, (size_t)size, fp) != (size_t)size) {
        fprintf(stderr, "%s is not a SPIR-V file\n", path);
        exit(1);
    }
    fclose(fp);
    *pSize = (size_t)size;
    return pCode;
}

static inline int has_capability(const uint32_t* pCode, size_t codeSize, uint32_t capability) {
    const uint32_t kOpCapability = 17;
    for (size_t i = 5; i < codeSize / 4 && (pCode[i] & 0xFFFF) == kOpCapability; i += pCode[i] >> 16) {
        if (pCode[i + 1] == capability) return 1;
    }
    return 0;
}

// ---------------------------------------------------------------------------------------------------------------------
// Instance and debug messenger

// The app's usual debug messenger callback
static inline VKAPI_ATTR VkBool32 VKAPI_CALL print_debug_message(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                                                 VkDebugUtilsMessageTypeFlagsEXT types,
                                                                 const VkDebugUtilsMessengerCallbackDataEXT* pData,
                                                                 void* pUserData) {
    (void)severity;
    (void)types;
    (void)pUserData;
    if (pData->pMessageIdName != NULL && strcmp(pData->pMessageIdName, "Loader Message") == 0) {
        return VK_FALSE;  // the loader logs a lot at the INFO severity
    }
    printf("[%s] %s\n", pData->pMessageIdName != NULL ? pData->pMessageIdName : "", pData->pMessage);
    return VK_FALSE;
}

static inline int has_instance_extension(const char* pName) {
    uint32_t count = 0;
    vkEnumerateInstanceExtensionProperties(NULL, &count, NULL);
    VkExtensionProperties* pProperties = (VkExtensionProperties*)calloc(count ? count : 1, sizeof(VkExtensionProperties));
    vkEnumerateInstanceExtensionProperties(NULL, &count, pProperties);
    int found = 0;
    for (uint32_t i = 0; i < count && !found; ++i) found = strcmp(pProperties[i].extensionName, pName) == 0;
    free(pProperties);
    return found;
}

typedef struct Instance {
    VkInstance instance;
    VkDebugUtilsMessengerEXT messenger;  // VK_NULL_HANDLE without VK_EXT_debug_utils
} Instance;

// A Vulkan 1.2 instance. With debug_messenger, also VK_EXT_debug_utils (if the loader has it) and a messenger that
// prints everything from WARNING up, and INFO too.
static inline Instance create_instance(const char* pName, int debug_messenger) {
    Instance result = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    const int debug_utils = debug_messenger && has_instance_extension(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    const char* pExtension = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
    VkApplicationInfo app_info = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = pName, .apiVersion = VK_API_VERSION_1_2};
    VkInstanceCreateInfo instance_ci = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                                        .pApplicationInfo = &app_info,
                                        .enabledExtensionCount = debug_utils ? 1 : 0,
                                        .ppEnabledExtensionNames = &pExtension};
    VK_CHECK(vkCreateInstance(&instance_ci, NULL, &result.instance));
    if (debug_utils) {
        PFN_vkCreateDebugUtilsMessengerEXT create_messenger =
            (PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr(result.instance, "vkCreateDebugUtilsMessengerEXT");
        VkDebugUtilsMessengerCreateInfoEXT messenger_ci = {
            .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
            .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                               VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
            .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT,
            .pfnUserCallback = print_debug_message};
        VK_CHECK(create_messenger(result.instance, &messenger_ci, NULL, &result.messenger));
    }
    return result;
}

static inline void destroy_instance(const Instance* pInstance) {
    if (pInstance->messenger != VK_NULL_HANDLE) {
        PFN_vkDestroyDebugUtilsMessengerEXT destroy_messenger =
            (PFN_vkDestroyDebugUtilsMessengerEXT)vkGetInstanceProcAddr(pInstance->instance, "vkDestroyDebugUtilsMessengerEXT");
        destroy_messenger(pInstance->instance, pInstance->messenger, NULL);
    }
    vkDestroyInstance(pInstance->instance, NULL);
}

// ---------------------------------------------------------------------------------------------------------------------
// Choosing a device

// Returns NULL if |gpu| has what the sample needs, else the name of what is missing
typedef const char* (*CheckDevice)(VkPhysicalDevice gpu, void* pUserData);

// The first Vulkan 1.2 device |check| is happy with (or only --device N)
static inline VkPhysicalDevice choose_device(VkInstance instance, const Options* pOptions, CheckDevice check, void* pUserData) {
    uint32_t count = 0;
    VK_CHECK(vkEnumeratePhysicalDevices(instance, &count, NULL));
    VkPhysicalDevice gpus[16];
    if (count > 16) count = 16;
    VK_CHECK(vkEnumeratePhysicalDevices(instance, &count, gpus));

    for (uint32_t i = 0; i < count; ++i) {
        if (pOptions->device_index >= 0 && (uint32_t)pOptions->device_index != i) continue;
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(gpus[i], &props);
        if (props.apiVersion < VK_API_VERSION_1_2) {
            printf("device %u (%s): needs Vulkan 1.2\n", i, props.deviceName);
            continue;
        }
        const char* pMissing = check(gpus[i], pUserData);
        if (pMissing != NULL) {
            printf("device %u (%s): no %s\n", i, props.deviceName, pMissing);
            continue;
        }
        printf("using device %u: %s\n", i, props.deviceName);
        return gpus[i];
    }
    return VK_NULL_HANDLE;
}

// For soft.c and printf.c: the patched shaders write through a buffer device address
static inline const char* check_buffer_device_address(VkPhysicalDevice gpu, void* pUserData) {
    VkPhysicalDeviceVulkan12Features* pVulkan12 = (VkPhysicalDeviceVulkan12Features*)pUserData;
    memset(pVulkan12, 0, sizeof(*pVulkan12));
    pVulkan12->sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    VkPhysicalDeviceFeatures2 features2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = pVulkan12};
    vkGetPhysicalDeviceFeatures2(gpu, &features2);
    return pVulkan12->bufferDeviceAddress ? NULL : "bufferDeviceAddress";
}

// A device with bufferDeviceAddress. pSupported is filled in with the Vulkan 1.2 features it has.
static inline VkPhysicalDevice pick_bda_device(VkInstance instance, const Options* pOptions,
                                               VkPhysicalDeviceVulkan12Features* pSupported) {
    return choose_device(instance, pOptions, check_buffer_device_address, pSupported);
}

// For sample.c: VK_KHR_shader_abort and the features the shader declares
typedef struct Features {
    VkPhysicalDeviceFeatures2 features2;
    VkPhysicalDeviceVulkan12Features vulkan12;  // shaderInt8
    VkPhysicalDeviceShaderAbortFeaturesKHR shader_abort;
    VkPhysicalDeviceShaderConstantDataFeaturesKHR constant_data;
    VkPhysicalDeviceFaultFeaturesKHR device_fault;
} Features;

static inline void chain_features(Features* pFeatures) {
    memset(pFeatures, 0, sizeof(*pFeatures));
    pFeatures->features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    pFeatures->vulkan12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    pFeatures->shader_abort.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ABORT_FEATURES_KHR;
    pFeatures->constant_data.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_CONSTANT_DATA_FEATURES_KHR;
    pFeatures->device_fault.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_KHR;
    pFeatures->features2.pNext = &pFeatures->vulkan12;
    pFeatures->vulkan12.pNext = &pFeatures->shader_abort;
    pFeatures->shader_abort.pNext = &pFeatures->constant_data;
    pFeatures->constant_data.pNext = &pFeatures->device_fault;
}

static inline int has_extension(VkPhysicalDevice gpu, const char* pName) {
    uint32_t count = 0;
    vkEnumerateDeviceExtensionProperties(gpu, NULL, &count, NULL);
    VkExtensionProperties* pProps = (VkExtensionProperties*)calloc(count ? count : 1, sizeof(VkExtensionProperties));
    vkEnumerateDeviceExtensionProperties(gpu, NULL, &count, pProps);
    int found = 0;
    for (uint32_t i = 0; i < count && !found; ++i) found = strcmp(pProps[i].extensionName, pName) == 0;
    free(pProps);
    return found;
}

static const char* const kDeviceExtensions[] = {
    VK_KHR_SHADER_ABORT_EXTENSION_NAME,          // OpAbortKHR
    VK_KHR_SHADER_CONSTANT_DATA_EXTENSION_NAME,  // required by VK_KHR_shader_abort, used for the strings by glslang
    VK_KHR_DEVICE_FAULT_EXTENSION_NAME,          // required by VK_KHR_shader_abort, how the message gets back
};

// Returns NULL if |gpu| can run the shader and fills in pEnable, else returns what is missing.
// Only what the shader declares is turned on, as a real application would.
static inline const char* enable_features(VkPhysicalDevice gpu, const uint32_t* pCode, size_t codeSize, Features* pEnable) {
    const uint32_t kCapabilityInt8 = 39;
    const uint32_t kCapabilityConstantDataKHR = 5146;
    const int needs_int8 = has_capability(pCode, codeSize, kCapabilityInt8);  // glslang's strings are int8 arrays
    const int needs_constant_data = has_capability(pCode, codeSize, kCapabilityConstantDataKHR);  // glslang only

    Features supported;
    chain_features(&supported);
    for (size_t i = 0; i < sizeof(kDeviceExtensions) / sizeof(kDeviceExtensions[0]); ++i) {
        if (!has_extension(gpu, kDeviceExtensions[i])) return kDeviceExtensions[i];
    }
    vkGetPhysicalDeviceFeatures2(gpu, &supported.features2);

    if (!supported.shader_abort.shaderAbort) return "shaderAbort";
    if (!supported.device_fault.deviceFault) return "deviceFault";
    if (needs_constant_data && !supported.constant_data.shaderConstantData) return "shaderConstantData";
    if (needs_int8 && !supported.vulkan12.shaderInt8) return "shaderInt8";

    chain_features(pEnable);
    pEnable->vulkan12.shaderInt8 = needs_int8 ? VK_TRUE : VK_FALSE;
    pEnable->shader_abort.shaderAbort = VK_TRUE;
    pEnable->device_fault.deviceFault = VK_TRUE;
    pEnable->constant_data.shaderConstantData = needs_constant_data ? VK_TRUE : VK_FALSE;
    return NULL;
}

typedef struct AbortDeviceCheck {
    const uint32_t* pCode;
    size_t codeSize;
    Features* pEnable;
} AbortDeviceCheck;

static inline const char* check_abort_device(VkPhysicalDevice gpu, void* pUserData) {
    const AbortDeviceCheck* pCheck = (const AbortDeviceCheck*)pUserData;
    return enable_features(gpu, pCheck->pCode, pCheck->codeSize, pCheck->pEnable);
}

static inline VkPhysicalDevice pick_device(VkInstance instance, const Options* pOptions, const uint32_t* pCode, size_t codeSize,
                                           Features* pEnable) {
    AbortDeviceCheck check = {pCode, codeSize, pEnable};
    return choose_device(instance, pOptions, check_abort_device, &check);
}

// ---------------------------------------------------------------------------------------------------------------------
// Device objects

static inline uint32_t find_compute_family(VkPhysicalDevice gpu) {
    uint32_t family_count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(gpu, &family_count, NULL);
    VkQueueFamilyProperties families[32];
    if (family_count > 32) family_count = 32;
    vkGetPhysicalDeviceQueueFamilyProperties(gpu, &family_count, families);
    uint32_t family = 0;
    while (family < family_count && !(families[family].queueFlags & VK_QUEUE_COMPUTE_BIT)) family++;
    return family;
}

// A device with one compute queue. pFeatures is the pNext of VkDeviceCreateInfo.
static inline VkDevice create_device(VkPhysicalDevice gpu, const void* pFeatures, uint32_t* pFamily, VkQueue* pQueue) {
    *pFamily = find_compute_family(gpu);
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo queue_ci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                        .queueFamilyIndex = *pFamily,
                                        .queueCount = 1,
                                        .pQueuePriorities = &priority};
    VkDeviceCreateInfo device_ci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                                    .pNext = pFeatures,
                                    .queueCreateInfoCount = 1,
                                    .pQueueCreateInfos = &queue_ci};
    VkDevice device;
    VK_CHECK(vkCreateDevice(gpu, &device_ci, NULL, &device));
    vkGetDeviceQueue(device, *pFamily, 0, pQueue);
    return device;
}

static inline uint32_t find_memory_type(VkPhysicalDevice gpu, uint32_t type_bits, VkMemoryPropertyFlags flags) {
    VkPhysicalDeviceMemoryProperties memory;
    vkGetPhysicalDeviceMemoryProperties(gpu, &memory);
    for (uint32_t i = 0; i < memory.memoryTypeCount; ++i) {
        if ((type_bits & (1u << i)) && (memory.memoryTypes[i].propertyFlags & flags) == flags) return i;
    }
    fprintf(stderr, "no host visible, host coherent memory\n");
    exit(1);
}

typedef struct MappedBuffer {
    VkBuffer buffer;
    VkDeviceMemory memory;
    void* pMapped;
    VkDeviceAddress address;
} MappedBuffer;

// A buffer with a device address (VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT) in
// host visible, host coherent memory, mapped until destroy_mapped_buffer()
static inline MappedBuffer create_mapped_buffer(VkPhysicalDevice gpu, VkDevice device, VkDeviceSize size) {
    MappedBuffer result;
    VkBufferCreateInfo buffer_ci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                    .size = size,
                                    .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT};
    VK_CHECK(vkCreateBuffer(device, &buffer_ci, NULL, &result.buffer));
    VkMemoryRequirements requirements;
    vkGetBufferMemoryRequirements(device, result.buffer, &requirements);
    VkMemoryAllocateFlagsInfo flags_info = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
                                            .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
    VkMemoryAllocateInfo allocate_info = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &flags_info,
        .allocationSize = requirements.size,
        .memoryTypeIndex = find_memory_type(gpu, requirements.memoryTypeBits,
                                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    VK_CHECK(vkAllocateMemory(device, &allocate_info, NULL, &result.memory));
    VK_CHECK(vkBindBufferMemory(device, result.buffer, result.memory, 0));
    VK_CHECK(vkMapMemory(device, result.memory, 0, VK_WHOLE_SIZE, 0, &result.pMapped));
    VkBufferDeviceAddressInfo address_info = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = result.buffer};
    result.address = vkGetBufferDeviceAddress(device, &address_info);
    return result;
}

static inline void destroy_mapped_buffer(VkDevice device, const MappedBuffer* pBuffer) {
    vkUnmapMemory(device, pBuffer->memory);
    vkDestroyBuffer(device, pBuffer->buffer, NULL);
    vkFreeMemory(device, pBuffer->memory, NULL);
}

typedef struct ComputePipeline {
    VkPipelineLayout layout;
    VkShaderModule module;
    VkPipeline pipeline;
} ComputePipeline;

// A compute pipeline with "main" as the entry point and push constants (of pushConstantSize bytes) as its only input
static inline ComputePipeline create_compute_pipeline(VkDevice device, const uint32_t* pCode, size_t codeSize,
                                                      uint32_t pushConstantSize) {
    ComputePipeline result;
    VkPushConstantRange push_range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, pushConstantSize};
    VkPipelineLayoutCreateInfo layout_ci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .pushConstantRangeCount = 1, .pPushConstantRanges = &push_range};
    VK_CHECK(vkCreatePipelineLayout(device, &layout_ci, NULL, &result.layout));

    VkShaderModuleCreateInfo module_ci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = codeSize, .pCode = pCode};
    VK_CHECK(vkCreateShaderModule(device, &module_ci, NULL, &result.module));

    VkComputePipelineCreateInfo pipeline_ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = result.layout};
    pipeline_ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    pipeline_ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pipeline_ci.stage.module = result.module;
    pipeline_ci.stage.pName = "main";
    VK_CHECK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &pipeline_ci, NULL, &result.pipeline));
    return result;
}

static inline void destroy_compute_pipeline(VkDevice device, const ComputePipeline* pPipeline) {
    vkDestroyPipeline(device, pPipeline->pipeline, NULL);
    vkDestroyShaderModule(device, pPipeline->module, NULL);
    vkDestroyPipelineLayout(device, pPipeline->layout, NULL);
}

typedef struct Commands {
    VkCommandPool pool;
    VkCommandBuffer cb;  // can be reset and recorded again
    VkFence fence;
} Commands;

static inline Commands create_commands(VkDevice device, uint32_t family) {
    Commands result;
    VkCommandPoolCreateInfo pool_ci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                       .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                       .queueFamilyIndex = family};
    VK_CHECK(vkCreateCommandPool(device, &pool_ci, NULL, &result.pool));
    VkCommandBufferAllocateInfo cb_ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                         .commandPool = result.pool,
                                         .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                         .commandBufferCount = 1};
    VK_CHECK(vkAllocateCommandBuffers(device, &cb_ai, &result.cb));
    VkFenceCreateInfo fence_ci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VK_CHECK(vkCreateFence(device, &fence_ci, NULL, &result.fence));
    return result;
}

// Submits the command buffer and waits up to 10 seconds for it
static inline void submit_and_wait(VkDevice device, VkQueue queue, const Commands* pCommands) {
    VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &pCommands->cb};
    VK_CHECK(vkQueueSubmit(queue, 1, &submit, pCommands->fence));
    VK_CHECK(vkWaitForFences(device, 1, &pCommands->fence, VK_TRUE, 10ull * 1000 * 1000 * 1000));
    VK_CHECK(vkResetFences(device, 1, &pCommands->fence));
}

static inline void destroy_commands(VkDevice device, const Commands* pCommands) {
    vkDestroyFence(device, pCommands->fence, NULL);
    vkDestroyCommandPool(device, pCommands->pool, NULL);
}

#endif  // SAMPLES_UTIL_H
