// SPDX-FileCopyrightText: 2026 Spencer Fricke spencer@lunarg.com
// SPDX-License-Identifier: MIT

#include "shader_abort_strip.h"
#include <string.h>

// From spirv.h
enum {
    kHeaderWords = 5,
    kOpExtension = 10,
    kOpCapability = 17,
    kOpConstantNull = 46,
    kOpDecorate = 71,
    kOpMemberDecorate = 72,
    kOpUnreachable = 255,
    kOpDecorateId = 332,
    kOpAbortKHR = 5121,
    kOpConstantDataKHR = 5147,
    kOpSpecConstantDataKHR = 5148,
    kOpDecorateString = 5632,        // OpDecorateStringGOOGLE
    kOpMemberDecorateString = 5633,  // OpMemberDecorateStringGOOGLE
    kCapabilityAbortKHR = 5120,
    kCapabilityConstantDataKHR = 5146,
    kDecorationSpecId = 1,
    kDecorationUTFEncodedKHR = 5145,
};

// Returns the word offset (from the start of the instruction) of the Decoration operand for every
// instruction that decorates something, or 0 if |opcode| is not a decorate instruction.
static size_t decoration_operand_offset(uint32_t opcode) {
    if (opcode == kOpDecorate || opcode == kOpDecorateId || opcode == kOpDecorateString) {
        return 2;  // OpDecorate <target> <decoration> ...
    }
    if (opcode == kOpMemberDecorate || opcode == kOpMemberDecorateString) {
        return 3;  // OpMemberDecorate <struct type> <member> <decoration> ...
    }
    return 0;
}

// Returns true if |id| is the Result <id> of an OpSpecConstantDataKHR. Those get turned into plain
// OpConstantNull, so a SpecId decoration pointing at them would no longer be legal.
static bool is_spec_constant_data_id(const uint32_t* spirv, size_t word_count, uint32_t id) {
    size_t offset = kHeaderWords;
    while (offset < word_count) {
        uint32_t opcode = spirv[offset] & 0xFFFF;
        uint32_t length = spirv[offset] >> 16;
        if (opcode == kOpSpecConstantDataKHR && spirv[offset + 2] == id) {
            return true;
        }
        offset += length;
    }
    return false;
}

bool has_shader_abort(const uint32_t* pCode, size_t codeSize) {
    // Only loop through the capabilities at the very start of the file
    const size_t word_count = codeSize / 4;
    size_t in_offset = kHeaderWords;
    while (in_offset < word_count) {
        uint32_t instruction = pCode[in_offset];
        uint32_t opcode = instruction & 0xFFFF;
        uint32_t length = instruction >> 16;

        // Capabilities are always first, nothing can be before
        if (opcode != kOpCapability) {
            break;
        }
        if (pCode[in_offset + 1] == kCapabilityAbortKHR) {
            return true;
        }
        in_offset += length;
    }

    return false;
}

int strip_abort_extensions(const uint32_t* pCode, size_t codeSize, uint32_t* out_pCode, size_t* out_codeSize) {
    // classic "pass in as bytes" but need as dword count
    const size_t word_count = codeSize / 4;

    memcpy(out_pCode, pCode, kHeaderWords * sizeof(uint32_t));
    size_t in_offset = kHeaderWords;
    size_t out_offset = kHeaderWords;

    while (in_offset < word_count) {
        const uint32_t* pInst = &pCode[in_offset];
        const uint32_t opcode = pInst[0] & 0xFFFF;
        const uint32_t length = pInst[0] >> 16;

        in_offset += length;

        const size_t decoration_offset = decoration_operand_offset(opcode);
        bool remove_inst = false;
        if (opcode == kOpCapability) {
            remove_inst = pInst[1] == kCapabilityAbortKHR || pInst[1] == kCapabilityConstantDataKHR;
        } else if (opcode == kOpExtension) {
            const char* pName = (const char*)(pInst + 1);
            remove_inst = strcmp(pName, "SPV_KHR_abort") == 0 || strcmp(pName, "SPV_KHR_constant_data") == 0;
        } else if (decoration_offset != 0) {
            // SpecId is only legal on a spec constant, and OpSpecConstantDataKHR becomes OpConstantNull below
            const uint32_t decoration = pInst[decoration_offset];
            remove_inst = decoration == kDecorationUTFEncodedKHR || (opcode == kOpDecorate && decoration == kDecorationSpecId &&
                                                                     is_spec_constant_data_id(pCode, word_count, pInst[1]));
        }

        if (remove_inst) {
            continue;
        }
        if (opcode == kOpAbortKHR) {
            // OpUnreachable is a block terminator too, so the block stays valid
            out_pCode[out_offset++] = (1 << 16) | kOpUnreachable;
        } else if (opcode == kOpConstantDataKHR || opcode == kOpSpecConstantDataKHR) {
            // Same Result Type and Result <id>, without the data
            out_pCode[out_offset++] = (3 << 16) | kOpConstantNull;
            out_pCode[out_offset++] = pInst[1];
            out_pCode[out_offset++] = pInst[2];
        } else {
            memcpy(&out_pCode[out_offset], pInst, length * sizeof(uint32_t));
            out_offset += length;
        }
    }

    *out_codeSize = out_offset * 4;
    return 0;
}
