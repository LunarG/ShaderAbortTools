// SPDX-FileCopyrightText: 2026 Spencer Fricke spencer@lunarg.com
// SPDX-License-Identifier: MIT

#include "shader_abort_reflect.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// From spirv.h
enum {
    kHeaderWords = 5,
    kOpDecorate = 71,
    kOpMemberDecorate = 72,
    kOpTypeInt = 21,
    kOpTypeFloat = 22,
    kOpTypeVector = 23,
    kOpTypeMatrix = 24,
    kOpTypeArray = 28,
    kOpTypePointer = 32,
    kOpTypeStruct = 30,
    kOpConstant = 43,
    kOpConstantComposite = 44,
    kOpConstantNull = 46,
    kOpSpecConstant = 50,
    kOpSpecConstantComposite = 51,
    kOpCompositeConstruct = 80,
    kOpCopyObject = 83,
    kOpCopyLogical = 400,
    kOpAbortKHR = 5121,
    kOpConstantDataKHR = 5147,
    kOpSpecConstantDataKHR = 5148,
    kDecorationRowMajor = 4,
    kDecorationArrayStride = 6,
    kDecorationMatrixStride = 7,
    kDecorationOffset = 35,
    kDecorationUTFEncodedKHR = 5145,
    kStorageClassPhysicalStorageBuffer = 5349,
};

// What type_size() gives for a type that can't be in a payload, or whose size can't be worked out: 0 is a real size,
// an empty struct's. Not UINT32_MAX, so that pStructSize, which holds a size + 1, can hold it too. The API reports it as
// 0 (api_size()).
static const uint32_t kSizeUnknown = UINT32_MAX - 1;

typedef struct ReflectModule {
    const uint32_t* pWords;
    size_t word_count;
    uint32_t* pIdToOffset;  // word offset of the instruction that defines an <id>, 0 if it isn't one this file needs
    // The size of a struct type + 1, 0 until it is worked out. A struct's size doesn't depend on where it is used, so it
    // is only worked out once: a struct of N structs of N structs ... would otherwise take N to the power of the depth.
    uint32_t* pStructSize;
    // Word range holding every OpDecorate / OpMemberDecorate
    // so looking one up doesn't scan the whole module.
    // Both 0 if there are none.
    size_t decoration_begin;
    size_t decoration_end;
} ReflectModule;

static uint32_t opcode_of(const uint32_t* pInst) { return pInst[0] & 0xFFFF; }
static uint32_t length_of(const uint32_t* pInst) { return pInst[0] >> 16; }

// Where the Result <id> is, for the instructions this file needs to look up. 0 for everything else.
static uint32_t result_id_operand(uint32_t opcode) {
    switch (opcode) {
        case kOpTypeInt:
        case kOpTypeFloat:
        case kOpTypeVector:
        case kOpTypeMatrix:
        case kOpTypeArray:
        case kOpTypeStruct:
        case kOpTypePointer:
            return 1;
        case kOpConstant:
        case kOpConstantComposite:
        case kOpConstantNull:
        case kOpSpecConstant:
        case kOpSpecConstantComposite:
        case kOpCompositeConstruct:
        case kOpCopyObject:
        case kOpCopyLogical:
        case kOpConstantDataKHR:
        case kOpSpecConstantDataKHR:
            return 2;
        default:
            return 0;
    }
}

static const uint32_t* find_definition(const ReflectModule* pModule, uint32_t id) {
    const uint32_t offset = pModule->pIdToOffset[id];
    return offset != 0 ? pModule->pWords + offset : NULL;
}

// a * b, or kSizeUnknown if either isn't known or the product doesn't fit
static uint32_t multiply_size(uint32_t a, uint32_t b) {
    return a == kSizeUnknown || b == kSizeUnknown || (b != 0 && a >= kSizeUnknown / b) ? kSizeUnknown : a * b;
}

// The first literal of an OpMemberDecorate, 1 if it has none, or |fallback| if the member doesn't have that
// decoration. RowMajor has no literal, check it with has_member_decoration().
static uint32_t find_member_decoration(const ReflectModule* pModule, uint32_t struct_id, uint32_t member, uint32_t decoration,
                                       uint32_t fallback) {
    for (size_t i = pModule->decoration_begin; i < pModule->decoration_end; i += length_of(pModule->pWords + i)) {
        const uint32_t* pInst = pModule->pWords + i;
        if (opcode_of(pInst) == kOpMemberDecorate && pInst[1] == struct_id && pInst[2] == member && pInst[3] == decoration) {
            return length_of(pInst) > 4 ? pInst[4] : 1;
        }
    }
    return fallback;
}

static bool has_member_decoration(const ReflectModule* pModule, uint32_t struct_id, uint32_t member, uint32_t decoration) {
    return find_member_decoration(pModule, struct_id, member, decoration, 0) != 0;
}

// The first literal of an OpDecorate, or |fallback|. For a decoration with no literal, returns 1 if it is there.
static uint32_t find_decoration(const ReflectModule* pModule, uint32_t id, uint32_t decoration, uint32_t fallback) {
    for (size_t i = pModule->decoration_begin; i < pModule->decoration_end; i += length_of(pModule->pWords + i)) {
        const uint32_t* pInst = pModule->pWords + i;
        if (opcode_of(pInst) == kOpDecorate && pInst[1] == id && pInst[2] == decoration) {
            return length_of(pInst) > 3 ? pInst[3] : 1;
        }
    }
    return fallback;
}

// The length of an OpTypeArray, the default value of an OpSpecConstant. 0 if it isn't one of those or an OpConstant.
static uint32_t array_length(const ReflectModule* pModule, const uint32_t* pArray) {
    const uint32_t* pLength = find_definition(pModule, pArray[3]);
    if (pLength == NULL || (opcode_of(pLength) != kOpConstant && opcode_of(pLength) != kOpSpecConstant)) {
        return 0;
    }
    return pLength[3];
}

// Size in bytes of a type in the payload, kSizeUnknown if it can't be worked out. Only a struct can be 0 bytes, so a
// scalar narrower than a byte, an ArrayStride of 0 or an array length that isn't known can't be sized. Matrix layout
// (MatrixStride, RowMajor) is a decoration on the struct member that holds the matrix, or the array of matrices, so
// that member is passed along.
static uint32_t type_size(const ReflectModule* pModule, uint32_t type_id, uint32_t parent_struct, uint32_t member) {
    const uint32_t* pInst = find_definition(pModule, type_id);
    if (pInst == NULL) {  // a bool, or a type from an extension
        return kSizeUnknown;
    }
    uint32_t size = kSizeUnknown;
    switch (opcode_of(pInst)) {
        case kOpTypeInt:
        case kOpTypeFloat:
            size = pInst[2] / 8;
            break;
        case kOpTypePointer:
            size = pInst[2] == kStorageClassPhysicalStorageBuffer ? 8 : 0;
            break;
        case kOpTypeVector:
            // Scalar layout, no padding
            size = multiply_size(pInst[3], type_size(pModule, pInst[2], 0, 0));
            break;
        case kOpTypeMatrix: {
            // The columns are vectors. A row-major matrix is stored as rows instead, MatrixStride apart.
            const uint32_t* pColumn = find_definition(pModule, pInst[2]);
            const uint32_t columns = pInst[3];
            const uint32_t rows = pColumn[3];
            const uint32_t component = type_size(pModule, pColumn[2], 0, 0);
            const bool row_major = has_member_decoration(pModule, parent_struct, member, kDecorationRowMajor);
            const uint32_t vectors = row_major ? rows : columns;
            const uint32_t tight = multiply_size(row_major ? columns : rows, component);
            const uint32_t stride = find_member_decoration(pModule, parent_struct, member, kDecorationMatrixStride, tight);
            size = multiply_size(vectors, stride);
            break;
        }
        case kOpTypeArray: {
            const uint32_t element = type_size(pModule, pInst[2], parent_struct, member);
            size = multiply_size(array_length(pModule, pInst), find_decoration(pModule, type_id, kDecorationArrayStride, element));
            break;
        }
        case kOpTypeStruct: {
            // Worked out the first time it is reached, and kept
            if (pModule->pStructSize[type_id] != 0) {
                return pModule->pStructSize[type_id] - 1;
            }
            // Ends where its last member ends, the members are not always in order of their Offset
            size = 0;
            for (uint32_t i = 0; i + 2 < length_of(pInst) && size != kSizeUnknown; ++i) {
                const uint32_t member_size = type_size(pModule, pInst[2 + i], type_id, i);
                const uint32_t offset = find_member_decoration(pModule, type_id, i, kDecorationOffset, 0);
                if (member_size == kSizeUnknown || offset >= kSizeUnknown - member_size) {
                    size = kSizeUnknown;
                } else if (offset + member_size > size) {
                    size = offset + member_size;
                }
            }
            pModule->pStructSize[type_id] = size + 1;
            return size;
        }
        default:
            break;
    }
    return size != 0 ? size : kSizeUnknown;
}

// type_size() as the API reports it, where 0 is also a size that isn't known
static uint32_t api_size(const ReflectModule* pModule, uint32_t type_id, uint32_t parent_struct, uint32_t member) {
    const uint32_t size = type_size(pModule, type_id, parent_struct, member);
    return size != kSizeUnknown ? size : 0;
}

static bool describe_scalar(const ReflectModule* pModule, uint32_t type_id, ShaderAbortReflectMember* pMember) {
    const uint32_t* pInst = find_definition(pModule, type_id);
    if (pInst == NULL) {
        return false;
    }
    if (opcode_of(pInst) == kOpTypeInt) {
        pMember->scalar_type = pInst[3] ? SHADER_ABORT_REFLECT_SCALAR_INT : SHADER_ABORT_REFLECT_SCALAR_UINT;
        pMember->bit_width = pInst[2];
    } else if (opcode_of(pInst) == kOpTypeFloat) {
        pMember->scalar_type = SHADER_ABORT_REFLECT_SCALAR_FLOAT;
        pMember->bit_width = pInst[2];
    } else if (opcode_of(pInst) == kOpTypePointer && pInst[2] == kStorageClassPhysicalStorageBuffer) {
        // A buffer reference (glslang puts the pointer itself in the message, for %p) is its 64-bit address
        pMember->scalar_type = SHADER_ABORT_REFLECT_SCALAR_UINT;
        pMember->bit_width = 64;
    } else {
        return false;
    }
    return true;
}

// |parent_struct| and |member| are where the type is used, for the matrix decorations. 0, 0 if it isn't in a struct.
static void describe_member(const ReflectModule* pModule, uint32_t type_id, uint32_t parent_struct, uint32_t member,
                            ShaderAbortReflectMember* pMember) {
    memset(pMember, 0, sizeof(*pMember));
    pMember->type_id = type_id;
    pMember->kind = SHADER_ABORT_REFLECT_KIND_OTHER;
    pMember->count = 1;
    pMember->size = api_size(pModule, type_id, parent_struct, member);

    if (describe_scalar(pModule, type_id, pMember)) {
        pMember->kind = SHADER_ABORT_REFLECT_KIND_SCALAR;
        return;
    }

    const uint32_t* pInst = find_definition(pModule, type_id);
    if (pInst == NULL) {
        return;
    }
    switch (opcode_of(pInst)) {
        case kOpTypeVector:
            if (describe_scalar(pModule, pInst[2], pMember)) {
                pMember->kind = SHADER_ABORT_REFLECT_KIND_VECTOR;
                pMember->count = pInst[3];
            }
            break;
        case kOpTypeMatrix: {
            const uint32_t* pColumn = find_definition(pModule, pInst[2]);
            if (describe_scalar(pModule, pColumn[2], pMember)) {
                pMember->kind = SHADER_ABORT_REFLECT_KIND_MATRIX;
                pMember->count = pInst[3];
                pMember->rows = pColumn[3];
                pMember->row_major = has_member_decoration(pModule, parent_struct, member, kDecorationRowMajor);
                const uint32_t vectors = pMember->row_major ? pMember->rows : pMember->count;
                pMember->matrix_stride = vectors != 0 ? pMember->size / vectors : 0;
            }
            break;
        }
        case kOpTypeArray:
            pMember->kind = SHADER_ABORT_REFLECT_KIND_ARRAY;
            pMember->count = array_length(pModule, pInst);
            pMember->array_stride = pMember->count != 0 ? pMember->size / pMember->count : 0;
            if (!describe_scalar(pModule, pInst[2], pMember)) {
                pMember->element_type_id = pInst[2];  // an array of vectors, matrices or structs
            }
            break;
        case kOpTypeStruct:
            pMember->kind = SHADER_ABORT_REFLECT_KIND_STRUCT;
            break;
        default:
            break;
    }
}

// Writes the bytes of constant |id| (an array of integers, or one integer of it) to pBytes, up to |capacity|.
// Returns how many bytes it wrote. |depth| is 0 for the array: its elements are integers, so one level is enough.
static size_t read_constant_bytes(const ReflectModule* pModule, uint32_t id, uint8_t* pBytes, size_t capacity, uint32_t depth) {
    const uint32_t* pInst = find_definition(pModule, id);
    if (pInst == NULL || depth > 1) {
        return 0;
    }
    const uint32_t size = api_size(pModule, pInst[1], 0, 0);
    const uint32_t opcode = opcode_of(pInst);

    size_t count = 0;
    if (opcode == kOpConstantDataKHR || opcode == kOpSpecConstantDataKHR || opcode == kOpConstant) {
        // The literal is the value's bytes packed into words, lowest byte first
        for (; count < size && count < capacity; ++count) {
            pBytes[count] = (uint8_t)(pInst[3 + count / 4] >> (8 * (count % 4)));
        }
    } else if (opcode == kOpConstantNull) {
        for (; count < size && count < capacity; ++count) {
            pBytes[count] = 0;
        }
    } else if (opcode == kOpConstantComposite || opcode == kOpSpecConstantComposite) {
        for (uint32_t i = 3; i < length_of(pInst) && count < capacity; ++i) {
            count += read_constant_bytes(pModule, pInst[i], pBytes + count, capacity - count, depth + 1);
        }
    }
    return count;
}

// Is |pText| (|size| bytes) a null-terminated string? Used when the array isn't decorated UTFEncodedKHR (Slang doesn't
// decorate it), so that an array of numbers in the first member isn't mistaken for the format string.
static bool looks_like_string(const char* pText, size_t size) {
    for (size_t i = 0; i < size; ++i) {
        const unsigned char c = (unsigned char)pText[i];
        if (c == '\0') {
            return true;
        }
        if (c < 0x20 && c != '\t' && c != '\n' && c != '\r') {
            return false;  // a control character, this is data, not text. Bytes >= 0x80 are allowed for UTF-8
        }
    }
    return false;  // no null terminator
}

// Follows OpAbortKHR's Message back to the constant with the format string, and copies the string out
static char* find_format_string(const ReflectModule* pModule, uint32_t message_id) {
    const uint32_t* pInst = find_definition(pModule, message_id);
    while (pInst != NULL && (opcode_of(pInst) == kOpCopyObject || opcode_of(pInst) == kOpCopyLogical)) {
        pInst = find_definition(pModule, pInst[3]);
    }
    if (pInst == NULL) {
        return NULL;  // made by an instruction this file doesn't look up
    }

    // When the message is a struct, the string is its first member
    uint32_t string_id = pInst[2];
    const uint32_t opcode = opcode_of(pInst);
    if (opcode == kOpCompositeConstruct || opcode == kOpConstantComposite || opcode == kOpSpecConstantComposite) {
        const uint32_t* pType = find_definition(pModule, pInst[1]);
        if (pType != NULL && opcode_of(pType) == kOpTypeStruct) {
            if (length_of(pInst) < 4) {
                return NULL;  // an empty struct
            }
            string_id = pInst[3];
        }
    }

    // It has to be a constant array of integers
    const uint32_t* pString = find_definition(pModule, string_id);
    if (pString == NULL) {
        return NULL;
    }
    ShaderAbortReflectMember type;
    describe_member(pModule, pString[1], 0, 0, &type);
    if (type.kind != SHADER_ABORT_REFLECT_KIND_ARRAY ||
        (type.scalar_type != SHADER_ABORT_REFLECT_SCALAR_INT && type.scalar_type != SHADER_ABORT_REFLECT_SCALAR_UINT)) {
        return NULL;
    }

    // Only an OpConstantNull can be bigger than the module, and its bytes are all 0
    const size_t capacity = type.size < pModule->word_count * 4 ? type.size : pModule->word_count * 4;
    char* pText = (char*)calloc(capacity + 1, 1);  // the + 1 guarantees a null terminator
    if (pText == NULL) {
        return NULL;
    }
    const size_t length = read_constant_bytes(pModule, string_id, (uint8_t*)pText, capacity, 0);
    const bool utf_encoded = find_decoration(pModule, pString[1], kDecorationUTFEncodedKHR, 0) != 0;
    if (length == 0 || (!utf_encoded && !looks_like_string(pText, length))) {
        free(pText);
        return NULL;
    }
    return pText;
}

static bool reflect_abort(const ReflectModule* pModule, size_t offset, ShaderAbortReflectAbort* pAbort) {
    const uint32_t* pInst = pModule->pWords + offset;
    pAbort->instruction_offset = (uint32_t)offset;
    pAbort->message_type_id = pInst[1];
    pAbort->message_id = pInst[2];

    const uint32_t* pType = find_definition(pModule, pAbort->message_type_id);
    const bool is_struct = pType != NULL && opcode_of(pType) == kOpTypeStruct;
    const uint32_t member_count = is_struct ? length_of(pType) - 2 : 1;

    ShaderAbortReflectMember* pMembers =
        (ShaderAbortReflectMember*)calloc(member_count ? member_count : 1, sizeof(ShaderAbortReflectMember));
    if (pMembers == NULL) {
        return false;
    }

    for (uint32_t i = 0; i < member_count; ++i) {
        if (is_struct) {
            describe_member(pModule, pType[2 + i], pAbort->message_type_id, i, &pMembers[i]);
            pMembers[i].offset = find_member_decoration(pModule, pAbort->message_type_id, i, kDecorationOffset, 0);
        } else {
            describe_member(pModule, pAbort->message_type_id, 0, 0, &pMembers[i]);
        }
    }

    pAbort->member_count = member_count;
    pAbort->pMembers = pMembers;
    pAbort->payload_size = api_size(pModule, pAbort->message_type_id, 0, 0);
    pAbort->pFormat = find_format_string(pModule, pAbort->message_id);
    return true;
}

ShaderAbortReflection* shader_abort_reflect_create(const uint32_t* pCode, size_t codeSize) {
    const uint32_t bound = pCode[3];
    uint32_t* pTables = (uint32_t*)calloc((size_t)bound * 2, sizeof(uint32_t));  // pIdToOffset, then pStructSize
    if (pTables == NULL) {
        return NULL;
    }
    ReflectModule module = {pCode, codeSize / 4, pTables, pTables + bound, 0, 0};

    // Pass 1: remember where the <id>s this file needs are defined, where the decorations are, and count the aborts
    uint32_t abort_count = 0;
    for (size_t i = kHeaderWords; i < module.word_count; i += length_of(pCode + i)) {
        const uint32_t opcode = opcode_of(pCode + i);
        const uint32_t length = length_of(pCode + i);
        const uint32_t result_operand = result_id_operand(opcode);
        if (result_operand != 0) {
            module.pIdToOffset[pCode[i + result_operand]] = (uint32_t)i;
        }
        if (opcode == kOpDecorate || opcode == kOpMemberDecorate) {
            module.decoration_begin = module.decoration_begin != 0 ? module.decoration_begin : i;
            module.decoration_end = i + length;
        }
        if (opcode == kOpAbortKHR) {
            abort_count++;
        }
    }

    // Pass 2: reflect each abort
    ShaderAbortReflection* pReflection = (ShaderAbortReflection*)calloc(1, sizeof(ShaderAbortReflection));
    bool ok = pReflection != NULL;
    if (ok && abort_count > 0) {
        pReflection->pAborts = (ShaderAbortReflectAbort*)calloc(abort_count, sizeof(ShaderAbortReflectAbort));
        ok = pReflection->pAborts != NULL;
    }
    for (size_t i = kHeaderWords; ok && i < module.word_count; i += length_of(pCode + i)) {
        if (opcode_of(pCode + i) == kOpAbortKHR) {
            ok = reflect_abort(&module, i, &pReflection->pAborts[pReflection->abort_count]);
            pReflection->abort_count += ok ? 1 : 0;
        }
    }

    free(pTables);
    if (!ok) {
        shader_abort_reflect_destroy(pReflection);
        return NULL;
    }
    return pReflection;
}

void shader_abort_reflect_destroy(ShaderAbortReflection* pReflection) {
    if (pReflection == NULL) {
        return;
    }
    for (uint32_t i = 0; i < pReflection->abort_count; ++i) {
        free(pReflection->pAborts[i].pFormat);
        free(pReflection->pAborts[i].pMembers);
    }
    free(pReflection->pAborts);
    free(pReflection);
}

static void type_name(const ShaderAbortReflectMember* pMember, char* pOut, size_t outSize) {
    static const char* kScalarNames[] = {"?", "int", "uint", "float"};
    const char* scalar = kScalarNames[pMember->scalar_type];
    switch (pMember->kind) {
        case SHADER_ABORT_REFLECT_KIND_SCALAR:
            snprintf(pOut, outSize, "%s%u", scalar, pMember->bit_width);
            break;
        case SHADER_ABORT_REFLECT_KIND_VECTOR:
            snprintf(pOut, outSize, "%s%u vector of %u", scalar, pMember->bit_width, pMember->count);
            break;
        case SHADER_ABORT_REFLECT_KIND_MATRIX:
            snprintf(pOut, outSize, "%s%u matrix %ux%u%s stride %u", scalar, pMember->bit_width, pMember->count, pMember->rows,
                     pMember->row_major ? " row-major" : "", pMember->matrix_stride);
            break;
        case SHADER_ABORT_REFLECT_KIND_ARRAY:
            if (pMember->element_type_id != 0) {
                snprintf(pOut, outSize, "(type %%%u)[%u] stride %u", pMember->element_type_id, pMember->count,
                         pMember->array_stride);
            } else if (pMember->array_stride != pMember->bit_width / 8) {
                snprintf(pOut, outSize, "%s%u[%u] stride %u", scalar, pMember->bit_width, pMember->count, pMember->array_stride);
            } else {
                snprintf(pOut, outSize, "%s%u[%u]", scalar, pMember->bit_width, pMember->count);
            }
            break;
        case SHADER_ABORT_REFLECT_KIND_STRUCT:
            snprintf(pOut, outSize, "struct (type %%%u)", pMember->type_id);
            break;
        default:
            snprintf(pOut, outSize, "(type %%%u)", pMember->type_id);
            break;
    }
}

int shader_abort_reflect_print(const uint32_t* pCode, size_t codeSize) {
    ShaderAbortReflection* pReflection = shader_abort_reflect_create(pCode, codeSize);
    if (pReflection == NULL) {
        return 1;
    }
    printf("%u OpAbortKHR in this shader\n", pReflection->abort_count);
    for (uint32_t a = 0; a < pReflection->abort_count; ++a) {
        const ShaderAbortReflectAbort* pAbort = &pReflection->pAborts[a];
        printf("\nabort %u: \"%s\"\n", a, pAbort->pFormat ? pAbort->pFormat : "(no format string)");
        printf("  payload is %u bytes\n", pAbort->payload_size);
        for (uint32_t m = 0; m < pAbort->member_count; ++m) {
            const ShaderAbortReflectMember* pMember = &pAbort->pMembers[m];
            char type[64];
            type_name(pMember, type, sizeof(type));
            if (m == 0 && pAbort->pFormat) {
                printf("  offset %3u  size %3u  %-24s the format string\n", pMember->offset, pMember->size, type);
            } else {
                printf("  offset %3u  size %3u  %s\n", pMember->offset, pMember->size, type);
            }
        }
    }
    shader_abort_reflect_destroy(pReflection);
    return 0;
}
