// SPDX-FileCopyrightText: 2026 Spencer Fricke spencer@lunarg.com
// SPDX-License-Identifier: MIT

#include "shader_printf.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// From spirv.h
enum {
    kOpUndef = 1,
    kOpName = 5,
    kOpString = 7,
    kOpLine = 8,
    kOpExtension = 10,
    kOpExtInstImport = 11,
    kOpExtInst = 12,
    kOpMemoryModel = 14,
    kOpCapability = 17,
    kOpTypeVoid = 19,
    kOpTypeBool = 20,
    kOpTypeInt = 21,
    kOpTypeFloat = 22,
    kOpTypeVector = 23,
    kOpTypeArray = 28,
    kOpTypeStruct = 30,
    kOpTypePointer = 32,
    kOpTypeFunction = 33,
    kOpTypeForwardPointer = 39,
    kOpConstant = 43,
    kOpConstantComposite = 44,
    kOpFunction = 54,
    kOpFunctionParameter = 55,
    kOpFunctionEnd = 56,
    kOpFunctionCall = 57,
    kOpStore = 62,
    kOpDecorate = 71,
    kOpMemberDecorate = 72,
    kOpGroupMemberDecorate = 75,
    kOpModuleProcessed = 330,
    kOpDecorateId = 332,
    kOpDecorateString = 5632,
    kOpMemberDecorateString = 5633,
    kOpCompositeConstruct = 80,
    kOpCompositeExtract = 81,
    kOpUConvert = 113,
    kOpSConvert = 114,
    kOpFConvert = 115,
    kOpBitcast = 124,
    kOpIAdd = 128,
    kOpIAddCarry = 149,
    kOpSelect = 169,
    kOpULessThanEqual = 178,
    kOpAtomicLoad = 227,
    kOpAtomicIAdd = 234,
    kOpAtomicUMax = 239,
    kOpSelectionMerge = 247,
    kOpLabel = 248,
    kOpBranch = 249,
    kOpBranchConditional = 250,
    kOpReturn = 253,
    kCapabilityPhysicalStorageBufferAddresses = 5347,
    kAddressingModelLogical = 0,
    kAddressingModelPhysicalStorageBuffer64 = 5348,
    kMemoryModelVulkan = 3,
    kStorageClassPhysicalStorageBuffer = 5349,
    kDecorationArrayStride = 6,
    kScopeDevice = 1,
    kScopeQueueFamily = 5,
    kMemoryAccessAligned = 2,
};

enum {
    kSpirvVersion1_5 = 0x00010500,
    kMaxPrintfSets = 4,           // OpExtInstImport "NonSemantic.DebugPrintf" is normally there once
    kMaxIdBound = 0x3FFFFF,       // the SPIR-V universal limit, which spirv-val checks
    kMaxConstantSlots = 1 << 28,  // the uint constant table, far more than the <id> bound allows
};

enum { kKindInt, kKindFloat, kKindBool, kKindPointer };

// One argument of a printf that a specifier prints
typedef struct Arg {
    uint32_t id;          // the OpExtInst operand
    uint32_t param_type;  // its type, except a PhysicalStorageBuffer pointer is passed as a uvec2
    uint32_t scalar;      // the type of a component
    uint32_t components;  // 1 for a scalar
    uint32_t kind;
    uint32_t width;  // bits of a component as the shader has it, 64 for a pointer
    bool is_signed;
    bool sign_extend;  // an 8 or 16-bit signed int printed with %d or %i
    uint32_t word;     // where the first component goes in the record, in uints
    uint32_t operand;  // what the OpFunctionCall passes, while it is written
    uint32_t param;    // its OpFunctionParameter, while the function is written
} Arg;

// One printf. It becomes a call to a function of its own that writes the record, so the block it is in isn't touched.
typedef struct Printf {
    size_t offset;  // word offset of the OpExtInst
    uint32_t void_type;
    uint32_t function_id;
    uint32_t function_type;  // the module's own if it has one that matches
    bool add_function_type;
    uint32_t array_id;    // uint[record_words], ArrayStride 4
    uint32_t pointer_id;  // PhysicalStorageBuffer pointer to array_id
    uint32_t record_size_id;
    uint32_t limit_id;      // capacity - record size, the largest offset the record can go at
    uint32_t record_words;  // the 8 byte size + the payload, rounded up to 8 bytes, in uints
    bool fits;              // the record fits in the buffer. One that can't is only counted, not written
    // [record_words] the size, the format string and padding, with 0 for the arguments' words. emit_globals() turns
    // each into the <id> of its OpConstant, and emit_function() puts the arguments' <id>s in.
    uint32_t* pWords;
    Arg* pArgs;  // the ones a specifier prints. The ones after them aren't written.
    uint32_t arg_count;
    bool dropped;  // it can't be written (see plan_printfs()), so it is removed and the app warned
} Printf;

typedef struct ConstantSlot {
    uint32_t value, id;  // id 0 is an empty slot
} ConstantSlot;

typedef struct Patcher {
    const uint32_t* pWords;
    size_t word_count;
    uint32_t version;
    uint32_t bound;
    uint64_t address;
    uint32_t capacity;  // bytes for messages after the header

    // From reading the module
    uint32_t* pDefs;  // [bound] word offset of the instruction that defines an <id>: types, OpString and values
    uint32_t printf_sets[kMaxPrintfSets];
    uint32_t printf_set_count;
    bool other_non_semantic;  // another NonSemantic.* import, which still needs SPV_KHR_non_semantic_info
    size_t types_begin;       // word offset of the first instruction after the annotations, where decorations are added
    size_t functions_begin;   // word offset of the first OpFunction
    uint32_t memory_model;
    bool has_psb_capability, has_psb_extension;
    Printf* pPrintfs;  // in the order they are in the module
    uint32_t printf_count;
    uint32_t printf_index;
    uint32_t kept_count;  // the ones not dropped. With none, the printfs and their import are only removed
    ShaderPrintfCallback pWarning;
    void* pWarningUserData;

    // <id>s of what is added. The types are the module's own if it has them.
    uint32_t next_id;
    uint32_t uint_type, bool_type, uvec2_type, float_type;
    bool add_uint, add_bool, add_uvec2, add_float;
    uint32_t carry_type;     // struct {uint, uint} for OpIAddCarry
    uint32_t uint_ptr_type;  // PhysicalStorageBuffer uint
    uint32_t zero_id, one_id, scope_id, capacity_id;
    uint32_t requested_address_id;        // uvec2 &header.requestedSize
    uint32_t written_address_id;          // uvec2 &header.messageDataSize
    uint32_t record_lo_id, record_hi_id;  // where the messages start
    ConstantSlot* pConstants;             // uint constants already added, so each value is added once
    uint32_t constant_mask;

    // Output
    uint32_t* pOut;  // NULL while only counting
    size_t out_capacity;
    size_t out_count;
    bool failed;  // unsupported or out of memory
    bool grow;    // pOut is this file's, put() makes it bigger
} Patcher;

static uint32_t opcode_of(const uint32_t* pInst) { return pInst[0] & 0xFFFF; }
static uint32_t length_of(const uint32_t* pInst) { return pInst[0] >> 16; }

static const uint32_t* find_definition(const Patcher* p, uint32_t id) {
    const uint32_t offset = p->pDefs[id];
    return offset != 0 ? p->pWords + offset : NULL;
}

// Every core type, OpTypeVoid to OpTypePipe. OpTypeForwardPointer is left out, the OpTypePointer is the definition.
static bool is_type_opcode(uint32_t opcode) { return opcode >= kOpTypeVoid && opcode < kOpTypeForwardPointer; }

// What comes before the types (sections 1 to 8 of the SPIR-V logical layout): capabilities, extensions, imports, the
// memory model, entry points, execution modes, debug instructions and annotations. A module's first type can be an
// extension's (OpTypeRayQueryKHR), so this is how the end of the annotations is found.
static bool is_preamble_opcode(uint32_t opcode) {
    return (opcode <= kOpCapability && opcode != kOpUndef && opcode != kOpLine && opcode != kOpExtInst) ||
           (opcode >= kOpDecorate && opcode <= kOpGroupMemberDecorate) ||
           (opcode >= kOpModuleProcessed && opcode <= kOpDecorateId) || opcode == kOpDecorateString ||
           opcode == kOpMemberDecorateString;
}

// |id| can be any instruction's word 1, which isn't always an <id>
static bool is_type(const Patcher* p, uint32_t id) {
    const uint32_t* pDef = id < p->bound ? find_definition(p, id) : NULL;
    return pDef != NULL && is_type_opcode(opcode_of(pDef));
}

static bool string_equals(const uint32_t* pInst, uint32_t first_word, const char* pName) {
    return strcmp((const char*)(pInst + first_word), pName) == 0;
}

static bool string_starts_with(const uint32_t* pInst, uint32_t first_word, const char* pPrefix) {
    return strncmp((const char*)(pInst + first_word), pPrefix, strlen(pPrefix)) == 0;
}

// The literal string starting at |first_word|, copied into a malloc'd C string
static char* read_string(const uint32_t* pInst, uint32_t first_word) {
    const char* pLiteral = (const char*)(pInst + first_word);
    const size_t size = strlen(pLiteral) + 1;
    char* pString = (char*)malloc(size);
    if (pString != NULL) {
        memcpy(pString, pLiteral, size);
    }
    return pString;
}

static bool is_printf(const Patcher* p, const uint32_t* pInst) {
    if (opcode_of(pInst) != kOpExtInst) {
        return false;
    }
    for (uint32_t i = 0; i < p->printf_set_count; ++i) {
        if (pInst[3] == p->printf_sets[i]) return true;
    }
    return false;
}

// Everything that is needed from the module before writing anything
static bool read_module(Patcher* p) {
    // 1st pass: find the imports and count the printfs
    for (size_t offset = 5; offset < p->word_count; offset += length_of(p->pWords + offset)) {
        const uint32_t* pInst = p->pWords + offset;
        if (opcode_of(pInst) == kOpExtInstImport) {
            if (string_equals(pInst, 2, "NonSemantic.DebugPrintf")) {
                if (p->printf_set_count == kMaxPrintfSets) {
                    return false;
                }
                p->printf_sets[p->printf_set_count++] = pInst[1];
            } else if (string_starts_with(pInst, 2, "NonSemantic.")) {
                p->other_non_semantic = true;
            }
        }
        p->printf_count += is_printf(p, pInst);  // every OpExtInstImport is before the first OpExtInst
    }
    if (p->printf_count == 0) {
        return true;  // copied as is
    }

    p->pDefs = (uint32_t*)calloc(p->bound, sizeof(uint32_t));
    p->pPrintfs = (Printf*)calloc(p->printf_count, sizeof(Printf));
    if (p->pDefs == NULL || p->pPrintfs == NULL) {
        return false;
    }

    // 2nd pass: definitions, capabilities and where the printfs are.
    //
    // There is no table here of which opcodes have a Result Type. Instead, an instruction whose first operand is a type
    // is taken to have a Result Type and a Result <id>. That holds for every instruction in the types section and in a
    // function. The decorations and names, which also start with a type, are all before the first type. The only
    // other instruction found that starts with a type is OpAbortKHR, whose second operand is a use, not a definition.
    // As a definition comes before any use (blocks are in dominance order), only the first one found is kept.
    uint32_t printf_count = 0;
    bool in_function = false;
    for (size_t offset = 5; offset < p->word_count; offset += length_of(p->pWords + offset)) {
        const uint32_t* pInst = p->pWords + offset;
        const uint32_t opcode = opcode_of(pInst);
        const uint32_t length = length_of(pInst);

        if (p->types_begin == 0 && !is_preamble_opcode(opcode)) {
            p->types_begin = offset;
        }
        if (is_type_opcode(opcode) || opcode == kOpString) {
            p->pDefs[pInst[1]] = (uint32_t)offset;
        } else if (opcode != kOpTypeForwardPointer && length > 2 && is_type(p, pInst[1]) && p->pDefs[pInst[2]] == 0) {
            p->pDefs[pInst[2]] = (uint32_t)offset;
        }

        if (opcode == kOpCapability) {
            p->has_psb_capability |= pInst[1] == kCapabilityPhysicalStorageBufferAddresses;
        } else if (opcode == kOpExtension) {
            p->has_psb_extension |= string_equals(pInst, 1, "SPV_KHR_physical_storage_buffer");
        } else if (opcode == kOpMemoryModel) {
            if (pInst[1] != kAddressingModelLogical && pInst[1] != kAddressingModelPhysicalStorageBuffer64) {
                return false;  // Kernel addressing
            }
            p->memory_model = pInst[2];
        } else if (opcode == kOpTypeBool) {
            p->bool_type = pInst[1];
        } else if (opcode == kOpTypeInt && pInst[2] == 32 && pInst[3] == 0) {
            p->uint_type = pInst[1];
        } else if (opcode == kOpTypeFloat && length == 3 && pInst[2] == 32) {
            p->float_type = pInst[1];  // not one with an FP Encoding operand
        } else if (opcode == kOpTypeVector && p->uint_type != 0 && pInst[2] == p->uint_type && pInst[3] == 2) {
            p->uvec2_type = pInst[1];
        } else if (opcode == kOpFunction) {
            in_function = true;
            if (p->functions_begin == 0) {
                p->functions_begin = offset;
            }
        } else if (opcode == kOpFunctionEnd) {
            in_function = false;
        } else if (is_printf(p, pInst)) {
            if (!in_function) {
                return false;  // a printf outside a function never runs
            }
            p->pPrintfs[printf_count++].offset = offset;
        }
    }
    return true;
}

static uint32_t new_id(Patcher* p) { return p->next_id++; }

// What an argument is. Only scalars and vectors of bool, int and float, and PhysicalStorageBuffer pointers, can be printed.
static bool classify_arg(Patcher* p, uint32_t id, Arg* pArg) {
    memset(pArg, 0, sizeof(*pArg));
    pArg->id = id;
    const uint32_t* pValue = find_definition(p, id);
    if (pValue == NULL || is_type_opcode(opcode_of(pValue)) || opcode_of(pValue) == kOpString) {
        return false;
    }
    const uint32_t* pType = find_definition(p, pValue[1]);
    pArg->param_type = pValue[1];
    pArg->scalar = pValue[1];
    pArg->components = 1;
    if (pType != NULL && opcode_of(pType) == kOpTypeVector) {
        pArg->scalar = pType[2];
        pArg->components = pType[3];
        pType = find_definition(p, pType[2]);
        if (pArg->components < 2 || pArg->components > 4) {
            return false;
        }
    }
    if (pType == NULL) {
        return false;  // a type from an extension
    }
    switch (opcode_of(pType)) {
        case kOpTypeBool:
            pArg->kind = kKindBool;
            pArg->width = 32;
            break;
        case kOpTypeInt:
            pArg->kind = kKindInt;
            pArg->width = pType[2];
            pArg->is_signed = pType[3] != 0;
            break;
        case kOpTypeFloat:
            pArg->kind = kKindFloat;
            pArg->width = pType[2];
            if (pArg->width < 32 && p->float_type == 0) {
                p->float_type = new_id(p);  // to widen it to
                p->add_float = true;
            }
            break;
        case kOpTypePointer:
            if (pType[2] != kStorageClassPhysicalStorageBuffer || pArg->components != 1) {
                return false;
            }
            // A PhysicalStorageBuffer pointer parameter would need Aliased or Restrict, so it is passed as a uvec2
            pArg->kind = kKindPointer;
            pArg->width = 64;
            pArg->param_type = p->uvec2_type;
            break;
        default:
            return false;
    }
    return pArg->width == 8 || pArg->width == 16 || pArg->width == 32 || pArg->width == 64;
}

static bool is_conversion(char c) { return c != '\0' && strchr("diuoxXaAeEfFgGp", c) != NULL; }

// Rewrites the format string into what shader_printf_read_messages() reads, which needs no types: each specifier says
// the vector size and the size of the argument it prints as stored in the record ("l" for 64-bit). 8 and 16-bit values
// are widened to 32 bits, so they lose their "h". debugPrintf's "%ul" is "%lx", and "%f" of a double is "%lf".
// Anything that isn't a debugPrintf specifier (%s, %c, %*d, a '%' at the end) gets its '%' escaped, so it is printed
// as written and doesn't take an argument.
//
// pOut needs room for 3 * strlen(pIn) + 1 chars. Returns how many arguments the specifiers print.
static uint32_t rewrite_format(const char* pIn, Arg* pArgs, uint32_t arg_count, char* pOut) {
    uint32_t used = 0;
    size_t o = 0;
    const char* c = pIn;
    while (*c != '\0') {
        if (*c != '%') {
            pOut[o++] = *c++;
            continue;
        }
        if (c[1] == '%') {
            pOut[o++] = '%';
            pOut[o++] = '%';
            c += 2;
            continue;
        }

        const char* pStart = c + 1;
        const char* s = pStart;
        while (*s != '\0' && strchr("-+ #0", *s) != NULL) s++;
        while (*s >= '0' && *s <= '9') s++;
        if (*s == '.') {
            s++;
            while (*s >= '0' && *s <= '9') s++;
        }
        const char* pNumbersEnd = s;  // the flags, width and precision are kept as written
        uint32_t written_components = 1;
        if (s[0] == 'v' && s[1] >= '2' && s[1] <= '4') {
            written_components = (uint32_t)(s[1] - '0');
            s += 2;
        }
        bool written_long = false;
        if (*s == 'l') {
            written_long = true;
            s += s[1] == 'l' ? 2 : 1;
        } else if (*s == 'h') {
            s += s[1] == 'h' ? 2 : 1;
        }
        char conversion = *s;
        if (!is_conversion(conversion)) {
            pOut[o++] = '%';
            pOut[o++] = '%';
            c = pStart;
            continue;
        }
        s++;

        Arg* pArg = used < arg_count ? &pArgs[used++] : NULL;
        const bool is_64 = pArg != NULL && pArg->width == 64;
        if (conversion == 'u' && !written_long && *s == 'l') {
            conversion = 'x';  // "%ul", whatever the argument is, the same as the Validation Layers read it
            s++;
        }
        if (conversion == 'p' && !is_64) {
            conversion = 'x';  // the reader takes %p as 64-bit
        }
        if (pArg != NULL && pArg->kind == kKindInt && pArg->width < 32) {
            pArg->sign_extend = pArg->is_signed && (conversion == 'd' || conversion == 'i');
        }

        pOut[o++] = '%';
        memcpy(pOut + o, pStart, (size_t)(pNumbersEnd - pStart));
        o += (size_t)(pNumbersEnd - pStart);
        const uint32_t components = pArg != NULL ? pArg->components : written_components;
        if (components > 1) {
            pOut[o++] = 'v';
            pOut[o++] = (char)('0' + components);
        }
        if (is_64 && conversion != 'p') {
            pOut[o++] = 'l';
        }
        pOut[o++] = conversion;
        c = s;
    }
    pOut[o] = '\0';
    return used;
}

// An OpTypeFunction returning |pPrintf->void_type| that takes its arguments. The module's own if it has one, as a
// second OpTypeFunction of the same type isn't allowed.
static uint32_t find_function_type(Patcher* p, const Printf* pPrintf) {
    for (size_t offset = p->types_begin; offset < p->functions_begin; offset += length_of(p->pWords + offset)) {
        const uint32_t* pInst = p->pWords + offset;
        if (opcode_of(pInst) != kOpTypeFunction || length_of(pInst) != 3 + pPrintf->arg_count || pInst[2] != pPrintf->void_type) {
            continue;
        }
        uint32_t i = 0;
        while (i < pPrintf->arg_count && pInst[3 + i] == pPrintf->pArgs[i].param_type) i++;
        if (i == pPrintf->arg_count) return pInst[1];
    }
    for (const Printf* pOther = p->pPrintfs; pOther < pPrintf; ++pOther) {
        if (!pOther->add_function_type || pOther->arg_count != pPrintf->arg_count || pOther->void_type != pPrintf->void_type) {
            continue;
        }
        uint32_t i = 0;
        while (i < pPrintf->arg_count && pOther->pArgs[i].param_type == pPrintf->pArgs[i].param_type) i++;
        if (i == pPrintf->arg_count) return pOther->function_type;
    }
    return 0;
}

// Marks a printf as dropped, and tells the app why. Only when writing the output, so the size call of the two-call
// shader_printf_patch() doesn't warn too.
static void drop_printf(Patcher* p, Printf* pPrintf, const char* pFormat, const char* pReason) {
    pPrintf->dropped = true;
    if (p->pWarning == NULL || p->pOut == NULL) {
        return;
    }
    char text[512];  // the format string is cut short if it doesn't fit
    snprintf(text, sizeof(text), "shader_printf: debugPrintf \"%.300s\" removed: %s", pFormat, pReason);
    p->pWarning(text, p->pWarningUserData);
}

// Works out the record of every printf, before the globals are written
static void plan_printfs(Patcher* p) {
    uint64_t total_words = 0;  // 64-bit: many printfs of one long string add up
    for (uint32_t i = 0; i < p->printf_count; ++i) {
        Printf* pPrintf = &p->pPrintfs[i];
        const uint32_t* pInst = p->pWords + pPrintf->offset;
        const uint32_t* pString = find_definition(p, pInst[5]);
        pPrintf->void_type = pInst[1];  // the function made for it returns this

        const uint32_t given = length_of(pInst) - 6;
        pPrintf->pArgs = (Arg*)calloc(given ? given : 1, sizeof(Arg));
        char* pFormat = read_string(pString, 2);
        char* pRewritten = pFormat != NULL ? (char*)malloc(strlen(pFormat) * 3 + 1) : NULL;
        if (pPrintf->pArgs == NULL || pRewritten == NULL) {
            free(pFormat);
            free(pRewritten);
            p->failed = true;
            return;
        }
        // A printf this can't write is dropped, with a warning. An argument that can't be printed (a struct, a matrix)
        // only matters if a specifier uses it, as the ones after the last specifier aren't passed. A string (glslang
        // passes one for "%s") is never printable, wherever it is.
        uint32_t first_unsupported = given, first_string = given;
        for (uint32_t a = 0; a < given; ++a) {
            if (!classify_arg(p, pInst[6 + a], &pPrintf->pArgs[a])) {
                const uint32_t* pDef = find_definition(p, pInst[6 + a]);
                if (first_unsupported == given) {
                    first_unsupported = a;
                }
                if (first_string == given && pDef != NULL && opcode_of(pDef) == kOpString) {
                    first_string = a;
                }
            }
        }
        pPrintf->arg_count = rewrite_format(pFormat, pPrintf->pArgs, given, pRewritten);
        char reason[128];
        if (first_string < given) {
            snprintf(reason, sizeof(reason), "argument %u is a string, which can't be printed", first_string + 1);
            drop_printf(p, pPrintf, pFormat, reason);
        } else if (first_unsupported < pPrintf->arg_count) {
            snprintf(reason, sizeof(reason),
                     "argument %u isn't a bool, int or float scalar or vector, or a PhysicalStorageBuffer pointer",
                     first_unsupported + 1);
            drop_printf(p, pPrintf, pFormat, reason);
        }

        // The payload is the format string, null-terminated and padded to 4 bytes, then the arguments in scalar layout:
        // the same as what glslang and Slang make for an abort message.
        const size_t string_bytes = strlen(pRewritten) + 1;
        size_t bytes = (string_bytes + 3) & ~(size_t)3;
        for (uint32_t a = 0; a < pPrintf->arg_count && !pPrintf->dropped; ++a) {
            Arg* pArg = &pPrintf->pArgs[a];
            const size_t component_bytes = pArg->width == 64 ? 8 : 4;
            bytes = (bytes + component_bytes - 1) & ~(component_bytes - 1);
            pArg->word = (uint32_t)(2 + bytes / 4);
            bytes += component_bytes * pArg->components;
        }
        // OpCompositeConstruct of the whole record has to fit in an instruction
        const size_t record_words = 2 + (bytes + 7) / 8 * 2;
        if (!pPrintf->dropped && record_words + 3 > 0xFFFF) {
            snprintf(reason, sizeof(reason), "its message is %zu bytes, more than fits in one instruction", bytes);
            drop_printf(p, pPrintf, pFormat, reason);
        }
        free(pFormat);
        if (pPrintf->dropped) {
            free(pRewritten);
            continue;
        }
        p->kept_count++;
        pPrintf->record_words = (uint32_t)record_words;
        pPrintf->fits = record_words * 4 <= p->capacity;
        total_words += pPrintf->record_words;
        pPrintf->pWords = (uint32_t*)calloc(record_words, sizeof(uint32_t));
        if (pPrintf->pWords == NULL) {
            free(pRewritten);
            p->failed = true;
            return;
        }
        pPrintf->pWords[0] = (uint32_t)bytes;  // [1] is the high half, 0
        for (size_t b = 0; b < string_bytes; ++b) {
            pPrintf->pWords[2 + b / 4] |= (uint32_t)(uint8_t)pRewritten[b] << (8 * (b % 4));
        }
        free(pRewritten);

        pPrintf->function_id = new_id(p);
        pPrintf->array_id = new_id(p);  // decorated before the globals are written
        pPrintf->function_type = find_function_type(p, pPrintf);
        if (pPrintf->function_type == 0) {
            pPrintf->function_type = new_id(p);
            pPrintf->add_function_type = true;
        }
    }

    // Room for every emit_constant() with the table at most half full: each printf's record words, array length,
    // record size and limit, and the ones in emit_globals()
    const uint64_t needed = 2 * (total_words + 32 + 3 * (uint64_t)p->printf_count);
    uint32_t slots = 64;
    while (slots < needed && slots < kMaxConstantSlots) slots *= 2;
    if (slots < needed) {
        p->failed = true;
        return;
    }
    p->constant_mask = slots - 1;
    p->pConstants = (ConstantSlot*)calloc(slots, sizeof(ConstantSlot));
    if (p->pConstants == NULL) {
        p->failed = true;
    }
}

static void put(Patcher* p, uint32_t word) {
    if (p->grow && p->out_count == p->out_capacity && !p->failed) {
        const size_t capacity = p->out_capacity * 2;
        uint32_t* pBigger = (uint32_t*)realloc(p->pOut, capacity * sizeof(uint32_t));
        if (pBigger == NULL) {
            p->failed = true;
        } else {
            p->pOut = pBigger;
            p->out_capacity = capacity;
        }
    }
    if (p->pOut != NULL && p->out_count < p->out_capacity) {
        p->pOut[p->out_count] = word;
    }
    p->out_count++;
}

static void emit_words(Patcher* p, uint32_t opcode, const uint32_t* pOperands, uint32_t count) {
    put(p, ((count + 1) << 16) | opcode);
    for (uint32_t i = 0; i < count; ++i) {
        put(p, pOperands[i]);
    }
}

// One function per operand count, emitN(p, opcode, operand 1, ... operand N)
static void emit1(Patcher* p, uint32_t opcode, uint32_t a) {
    const uint32_t operands[] = {a};
    emit_words(p, opcode, operands, 1);
}
static void emit2(Patcher* p, uint32_t opcode, uint32_t a, uint32_t b) {
    const uint32_t operands[] = {a, b};
    emit_words(p, opcode, operands, 2);
}
static void emit3(Patcher* p, uint32_t opcode, uint32_t a, uint32_t b, uint32_t c) {
    const uint32_t operands[] = {a, b, c};
    emit_words(p, opcode, operands, 3);
}
static void emit4(Patcher* p, uint32_t opcode, uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    const uint32_t operands[] = {a, b, c, d};
    emit_words(p, opcode, operands, 4);
}
static void emit5(Patcher* p, uint32_t opcode, uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e) {
    const uint32_t operands[] = {a, b, c, d, e};
    emit_words(p, opcode, operands, 5);
}
static void emit6(Patcher* p, uint32_t opcode, uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e, uint32_t f) {
    const uint32_t operands[] = {a, b, c, d, e, f};
    emit_words(p, opcode, operands, 6);
}

static void copy_instruction(Patcher* p, const uint32_t* pInst) {
    for (uint32_t i = 0; i < length_of(pInst); ++i) {
        put(p, pInst[i]);
    }
}

static void emit_string_instruction(Patcher* p, uint32_t opcode, const char* pString) {
    const size_t bytes = strlen(pString) + 1;
    const uint32_t words = (uint32_t)((bytes + 3) / 4);
    put(p, ((words + 1) << 16) | opcode);
    for (uint32_t w = 0; w < words; ++w) {
        uint32_t word = 0;
        for (uint32_t b = 0; b < 4 && w * 4 + b < bytes; ++b) {
            word |= (uint32_t)(uint8_t)pString[w * 4 + b] << (b * 8);
        }
        put(p, word);
    }
}

// A uint OpConstant, added the first time a value is asked for
static uint32_t emit_constant(Patcher* p, uint32_t value) {
    uint32_t slot = (value * 2654435761u) & p->constant_mask;
    while (p->pConstants[slot].id != 0 && p->pConstants[slot].value != value) {
        slot = (slot + 1) & p->constant_mask;
    }
    if (p->pConstants[slot].id == 0) {
        p->pConstants[slot].value = value;
        p->pConstants[slot].id = new_id(p);
        emit3(p, kOpConstant, p->uint_type, p->pConstants[slot].id, value);
    }
    return p->pConstants[slot].id;
}

static uint32_t emit_address(Patcher* p, uint64_t value) {
    const uint32_t id = new_id(p);
    emit3(p, kOpConstant, p->uint_type, id, (uint32_t)value);
    return id;
}

// A uvec2 of an address. Its words are emitted one statement at a time, so every compiler numbers them the same.
static uint32_t emit_address_uvec2(Patcher* p, uint64_t value) {
    const uint32_t lo_id = emit_address(p, value);
    const uint32_t hi_id = emit_address(p, value >> 32);
    const uint32_t id = new_id(p);
    emit4(p, kOpConstantComposite, p->uvec2_type, id, lo_id, hi_id);
    return id;
}

// Types and constants, added just before the first function
static void emit_globals(Patcher* p) {
    if (p->add_uint) {
        emit3(p, kOpTypeInt, p->uint_type, 32, 0);
    }
    if (p->add_bool) {
        emit1(p, kOpTypeBool, p->bool_type);
    }
    if (p->add_float) {
        emit2(p, kOpTypeFloat, p->float_type, 32);
    }
    if (p->add_uvec2) {
        emit3(p, kOpTypeVector, p->uvec2_type, p->uint_type, 2);
    }
    p->carry_type = new_id(p);
    p->uint_ptr_type = new_id(p);
    emit3(p, kOpTypeStruct, p->carry_type, p->uint_type, p->uint_type);
    emit3(p, kOpTypePointer, p->uint_ptr_type, kStorageClassPhysicalStorageBuffer, p->uint_type);

    // Device scope needs another capability with the Vulkan memory model, QueueFamily doesn't
    p->scope_id = emit_constant(p, p->memory_model == kMemoryModelVulkan ? kScopeQueueFamily : kScopeDevice);
    p->zero_id = emit_constant(p, 0);
    p->one_id = emit_constant(p, 1);
    p->capacity_id = emit_constant(p, p->capacity);
    const uint64_t requested = p->address + offsetof(ShaderPrintfHeader, requestedSize);
    const uint64_t written = p->address + offsetof(ShaderPrintfHeader, messageDataSize);
    const uint64_t records = p->address + SHADER_PRINTF_HEADER_SIZE;
    // Not shared with other constants, so the output size doesn't depend on the address
    p->requested_address_id = emit_address_uvec2(p, requested);
    p->written_address_id = emit_address_uvec2(p, written);
    p->record_lo_id = emit_address(p, records);
    p->record_hi_id = emit_address(p, records >> 32);

    for (uint32_t i = 0; i < p->printf_count; ++i) {
        Printf* pPrintf = &p->pPrintfs[i];
        if (pPrintf->dropped) {
            continue;
        }
        emit3(p, kOpTypeArray, pPrintf->array_id, p->uint_type, emit_constant(p, pPrintf->record_words));
        pPrintf->pointer_id = new_id(p);
        emit3(p, kOpTypePointer, pPrintf->pointer_id, kStorageClassPhysicalStorageBuffer, pPrintf->array_id);
        pPrintf->record_size_id = emit_constant(p, pPrintf->record_words * 4);
        if (pPrintf->fits) {
            pPrintf->limit_id = emit_constant(p, p->capacity - pPrintf->record_words * 4);
        }
        for (uint32_t w = 0; pPrintf->fits && w < pPrintf->record_words; ++w) {
            pPrintf->pWords[w] = emit_constant(p, pPrintf->pWords[w]);
        }
        if (pPrintf->add_function_type) {
            put(p, ((3 + pPrintf->arg_count) << 16) | kOpTypeFunction);
            put(p, pPrintf->function_type);
            put(p, pPrintf->void_type);
            for (uint32_t a = 0; a < pPrintf->arg_count; ++a) {
                put(p, pPrintf->pArgs[a].param_type);
            }
        }
    }
}

// Whether |id| is removed from the module: a DebugPrintf import, or the result of a printf that was dropped. Its OpName
// or decoration has to go with it.
static bool is_removed_id(const Patcher* p, uint32_t id) {
    for (uint32_t i = 0; i < p->printf_set_count; ++i) {
        if (p->printf_sets[i] == id) return true;
    }
    for (uint32_t i = 0; p->kept_count < p->printf_count && i < p->printf_count; ++i) {
        if (p->pPrintfs[i].dropped && p->pWords[p->pPrintfs[i].offset + 2] == id) return true;
    }
    return false;
}

// Replaces "%r = OpExtInst %void %DebugPrintf 1 %format args..." with "%r = OpFunctionCall %void %function args..."
static void emit_call(Patcher* p, const uint32_t* pInst) {
    Printf* pPrintf = &p->pPrintfs[p->printf_index++];
    if (pPrintf->dropped) {
        return;  // its result is void, so nothing uses it
    }
    for (uint32_t a = 0; a < pPrintf->arg_count; ++a) {
        Arg* pArg = &pPrintf->pArgs[a];
        pArg->operand = pArg->id;
        if (pArg->kind == kKindPointer) {
            pArg->operand = new_id(p);
            emit3(p, kOpBitcast, p->uvec2_type, pArg->operand, pArg->id);
        }
    }
    put(p, ((4 + pPrintf->arg_count) << 16) | kOpFunctionCall);
    put(p, pInst[1]);
    put(p, pInst[2]);
    put(p, pPrintf->function_id);
    for (uint32_t a = 0; a < pPrintf->arg_count; ++a) {
        put(p, pPrintf->pArgs[a].operand);
    }
}

// A pointer to (lo, hi) + offset. The 64-bit add is done in 32-bit halves so the shader doesn't need Int64.
static uint32_t emit_pointer(Patcher* p, uint32_t lo_id, uint32_t hi_id, uint32_t offset_id, uint32_t pointer_type) {
    const uint32_t sum = new_id(p), lo = new_id(p), carry = new_id(p), hi = new_id(p), address = new_id(p), pointer = new_id(p);
    emit4(p, kOpIAddCarry, p->carry_type, sum, lo_id, offset_id);
    emit4(p, kOpCompositeExtract, p->uint_type, lo, sum, 0);
    emit4(p, kOpCompositeExtract, p->uint_type, carry, sum, 1);
    emit4(p, kOpIAdd, p->uint_type, hi, hi_id, carry);
    emit4(p, kOpCompositeConstruct, p->uvec2_type, address, lo, hi);
    emit3(p, kOpBitcast, pointer_type, pointer, address);
    return pointer;
}

// Puts an argument into its record words, as 32-bit words (8 and 16-bit values are widened) and 64-bit pairs, low word
// first. Bools are 0 or 1.
static void emit_arg_words(Patcher* p, const Arg* pArg, uint32_t* pWords) {
    const uint32_t step = pArg->width == 64 ? 2 : 1;
    for (uint32_t c = 0; c < pArg->components; ++c) {
        uint32_t* pWord = &pWords[pArg->word + c * step];
        uint32_t value = pArg->param;
        if (pArg->components > 1) {
            value = new_id(p);
            emit4(p, kOpCompositeExtract, pArg->scalar, value, pArg->param, c);
        }
        if (pArg->kind == kKindBool) {
            pWord[0] = new_id(p);
            emit5(p, kOpSelect, p->uint_type, pWord[0], value, p->one_id, p->zero_id);
        } else if (pArg->width == 64) {
            uint32_t halves = value;  // a pointer is already a uvec2
            if (pArg->kind != kKindPointer) {
                halves = new_id(p);
                emit3(p, kOpBitcast, p->uvec2_type, halves, value);
            }
            pWord[0] = new_id(p);
            pWord[1] = new_id(p);
            emit4(p, kOpCompositeExtract, p->uint_type, pWord[0], halves, 0);
            emit4(p, kOpCompositeExtract, p->uint_type, pWord[1], halves, 1);
        } else if (pArg->width == 32) {
            pWord[0] = value;
            if (pArg->scalar != p->uint_type) {
                pWord[0] = new_id(p);
                emit3(p, kOpBitcast, p->uint_type, pWord[0], value);
            }
        } else if (pArg->kind == kKindInt) {
            pWord[0] = new_id(p);
            emit3(p, pArg->sign_extend ? kOpSConvert : kOpUConvert, p->uint_type, pWord[0], value);
        } else {
            const uint32_t widened = new_id(p);
            pWord[0] = new_id(p);
            emit3(p, kOpFConvert, p->float_type, widened, value);
            emit3(p, kOpBitcast, p->uint_type, pWord[0], widened);
        }
    }
}

// The function a printf calls:
//
//     amount = requestedSize <= capacity ? record_size : 0
//     offset = atomicAdd(requestedSize, amount)
//     if (offset <= capacity - record_size) {
//         messages[offset] = uint[record_size / 4]{payload_size, 0, format string, args...}
//         atomicMax(messageDataSize, offset + record_size)
//     }
//
// Adding 0 once the buffer is full stops requestedSize from wrapping around. It is <= and not <, so a buffer that is
// exactly full still takes one more reservation, and requestedSize > messageDataSize whenever a message was dropped.
// Only a message that fits is written, and they are reserved in order, so every byte up to messageDataSize is a whole
// message. The check isn't "offset + record_size <= capacity", which can wrap around: requestedSize can go past the
// capacity by a record for each invocation that read it before any of them added to it. A record bigger than the
// buffer is only counted.
//
// Being a function of its own is what keeps the printf's block as it was: the "if" is in here, so the caller doesn't
// need to be split, and that works the same in a loop header or a continue construct.
static void emit_function(Patcher* p, Printf* pPrintf) {
    emit4(p, kOpFunction, pPrintf->void_type, pPrintf->function_id, 0, pPrintf->function_type);
    for (uint32_t a = 0; a < pPrintf->arg_count; ++a) {
        Arg* pArg = &pPrintf->pArgs[a];
        pArg->param = new_id(p);
        emit2(p, kOpFunctionParameter, pArg->param_type, pArg->param);
    }
    emit1(p, kOpLabel, new_id(p));
    const uint32_t requested_ptr = new_id(p), current = new_id(p), has_room = new_id(p), amount = new_id(p);
    const uint32_t offset = new_id(p);
    emit3(p, kOpBitcast, p->uint_ptr_type, requested_ptr, p->requested_address_id);
    emit5(p, kOpAtomicLoad, p->uint_type, current, requested_ptr, p->scope_id, p->zero_id);
    emit4(p, kOpULessThanEqual, p->bool_type, has_room, current, p->capacity_id);
    emit5(p, kOpSelect, p->uint_type, amount, has_room, pPrintf->record_size_id, p->zero_id);
    emit6(p, kOpAtomicIAdd, p->uint_type, offset, requested_ptr, p->scope_id, p->zero_id, amount);
    if (pPrintf->fits) {
        const uint32_t fits = new_id(p), end = new_id(p), write_label = new_id(p), merge_label = new_id(p);
        emit4(p, kOpULessThanEqual, p->bool_type, fits, offset, pPrintf->limit_id);
        emit2(p, kOpSelectionMerge, merge_label, 0);
        emit3(p, kOpBranchConditional, fits, write_label, merge_label);

        emit1(p, kOpLabel, write_label);
        emit4(p, kOpIAdd, p->uint_type, end, offset, pPrintf->record_size_id);
        for (uint32_t a = 0; a < pPrintf->arg_count; ++a) {
            emit_arg_words(p, &pPrintf->pArgs[a], pPrintf->pWords);
        }
        const uint32_t record = new_id(p);
        put(p, ((3 + pPrintf->record_words) << 16) | kOpCompositeConstruct);
        put(p, pPrintf->array_id);
        put(p, record);
        for (uint32_t w = 0; w < pPrintf->record_words; ++w) {
            put(p, pPrintf->pWords[w]);
        }
        const uint32_t record_ptr = emit_pointer(p, p->record_lo_id, p->record_hi_id, offset, pPrintf->pointer_id);
        emit4(p, kOpStore, record_ptr, record, kMemoryAccessAligned, 8);
        const uint32_t written_ptr = new_id(p), unused = new_id(p);
        emit3(p, kOpBitcast, p->uint_ptr_type, written_ptr, p->written_address_id);
        emit6(p, kOpAtomicUMax, p->uint_type, unused, written_ptr, p->scope_id, p->zero_id, end);
        emit1(p, kOpBranch, merge_label);
        emit1(p, kOpLabel, merge_label);
    }
    emit_words(p, kOpReturn, NULL, 0);
    emit_words(p, kOpFunctionEnd, NULL, 0);
}

static void emit_module(Patcher* p) {
    for (size_t i = 0; i < 5; ++i) {
        put(p, p->pWords[i]);  // the bound (word 3) is fixed at the end
    }

    bool capabilities_done = false, extensions_done = false;
    for (size_t offset = 5; offset < p->word_count && !p->failed; offset += length_of(p->pWords + offset)) {
        const uint32_t* pInst = p->pWords + offset;
        const uint32_t opcode = opcode_of(pInst);

        // Nothing is added when every printf was dropped
        if (!capabilities_done && opcode != kOpCapability) {
            if (p->kept_count > 0 && !p->has_psb_capability) {
                emit1(p, kOpCapability, kCapabilityPhysicalStorageBufferAddresses);
            }
            capabilities_done = true;
        }
        if (!extensions_done && opcode != kOpCapability && opcode != kOpExtension) {
            // Core in 1.5. Also added when the capability is already there from SPV_EXT_physical_storage_buffer: before
            // 1.5, an OpBitcast from a uvec2 to a pointer needs the KHR extension.
            if (p->kept_count > 0 && !p->has_psb_extension && p->version < kSpirvVersion1_5) {
                emit_string_instruction(p, kOpExtension, "SPV_KHR_physical_storage_buffer");
            }
            extensions_done = true;
        }
        if (offset == p->types_begin) {
            for (uint32_t i = 0; i < p->printf_count; ++i) {
                if (!p->pPrintfs[i].dropped) {
                    emit3(p, kOpDecorate, p->pPrintfs[i].array_id, kDecorationArrayStride, 4);
                }
            }
        }
        if (offset == p->functions_begin && p->kept_count > 0) {
            emit_globals(p);
        }

        if (opcode == kOpExtension) {
            // Only needed for a NonSemantic import, and the DebugPrintf one goes
            if (p->other_non_semantic || !string_equals(pInst, 1, "SPV_KHR_non_semantic_info")) {
                copy_instruction(p, pInst);
            }
        } else if (opcode == kOpExtInstImport) {
            if (!string_equals(pInst, 2, "NonSemantic.DebugPrintf")) {
                copy_instruction(p, pInst);
            }
        } else if (opcode == kOpMemoryModel && p->kept_count > 0) {
            emit2(p, kOpMemoryModel, kAddressingModelPhysicalStorageBuffer64, pInst[2]);
        } else if (is_printf(p, pInst)) {
            emit_call(p, pInst);
        } else if ((opcode == kOpName || opcode == kOpDecorate || opcode == kOpDecorateId || opcode == kOpDecorateString) &&
                   is_removed_id(p, pInst[1])) {
            // removed with what it names or decorates
        } else {
            copy_instruction(p, pInst);
        }
    }
    for (uint32_t i = 0; i < p->printf_count && !p->failed; ++i) {
        if (!p->pPrintfs[i].dropped) {
            emit_function(p, &p->pPrintfs[i]);
        }
    }
    if (p->next_id > kMaxIdBound) {
        p->failed = true;
    }

    if (p->pOut != NULL && p->out_count <= p->out_capacity) {
        p->pOut[3] = p->next_id;
    }
}

// Runs the patcher once, into p->pOut (NULL to only count, or a buffer that grows if p->grow is set)
static bool patch(Patcher* p, const uint32_t* pCode, size_t codeSize, VkDeviceAddress bufferAddress, VkDeviceSize bufferSize) {
    // The size doesn't depend on the address, so a size query can pass 0 before the buffer exists
    if ((bufferAddress == 0 && p->pOut != NULL) || bufferAddress % 8 != 0 || bufferSize < 16 || bufferSize > (1u << 30)) {
        return false;
    }
    p->pWords = pCode;
    p->word_count = codeSize / 4;
    p->version = pCode[1];
    p->bound = pCode[3];
    p->address = bufferAddress;
    p->capacity = (uint32_t)((bufferSize - SHADER_PRINTF_HEADER_SIZE) & ~(uint64_t)7);

    bool ok = read_module(p);
    if (ok && p->printf_count == 0) {
        // Nothing to do, so a plain copy
        for (size_t i = 0; i < p->word_count; ++i) {
            put(p, pCode[i]);
        }
        ok = !p->failed;
    } else if (ok) {
        p->next_id = p->bound;
        // Needed before planning, as a pointer argument is passed as a uvec2
        p->add_uint = p->uint_type == 0;
        p->add_bool = p->bool_type == 0;
        p->add_uvec2 = p->uvec2_type == 0;
        p->uint_type = p->add_uint ? new_id(p) : p->uint_type;
        p->bool_type = p->add_bool ? new_id(p) : p->bool_type;
        p->uvec2_type = p->add_uvec2 ? new_id(p) : p->uvec2_type;
        plan_printfs(p);
        if (!p->failed) {
            emit_module(p);
        }
        ok = !p->failed;
    }

    free(p->pDefs);
    for (uint32_t i = 0; p->pPrintfs != NULL && i < p->printf_count; ++i) {
        free(p->pPrintfs[i].pArgs);
        free(p->pPrintfs[i].pWords);
    }
    free(p->pPrintfs);
    free(p->pConstants);
    return ok;
}

bool shader_printf_patch(const uint32_t* pCode, size_t codeSize, VkDeviceAddress bufferAddress, VkDeviceSize bufferSize,
                         uint32_t* pOutCode, size_t* pOutCodeSize, ShaderPrintfCallback pWarningCallback, void* pUserData) {
    Patcher patcher;
    memset(&patcher, 0, sizeof(patcher));
    patcher.pWarning = pWarningCallback;
    patcher.pWarningUserData = pUserData;
    patcher.pOut = pOutCode;
    patcher.out_capacity = pOutCode != NULL ? *pOutCodeSize / 4 : 0;
    if (!patch(&patcher, pCode, codeSize, bufferAddress, bufferSize) ||
        (pOutCode != NULL && patcher.out_count > patcher.out_capacity)) {
        return false;
    }
    *pOutCodeSize = patcher.out_count * 4;
    return true;
}

uint32_t* shader_printf_patch_alloc(const uint32_t* pCode, size_t codeSize, VkDeviceAddress bufferAddress, VkDeviceSize bufferSize,
                                    size_t* pOutCodeSize, ShaderPrintfCallback pWarningCallback, void* pUserData) {
    Patcher patcher;
    memset(&patcher, 0, sizeof(patcher));
    patcher.pWarning = pWarningCallback;
    patcher.pWarningUserData = pUserData;
    patcher.grow = true;
    patcher.out_capacity = codeSize / 2 > 4096 ? codeSize / 2 : 4096;  // twice the input in words, most outputs fit
    patcher.pOut = (uint32_t*)malloc(patcher.out_capacity * sizeof(uint32_t));
    if (patcher.pOut == NULL || !patch(&patcher, pCode, codeSize, bufferAddress, bufferSize)) {
        free(patcher.pOut);
        return NULL;
    }
    *pOutCodeSize = patcher.out_count * 4;
    return patcher.pOut;
}

// ---------------------------------------------------------------------------------------------------------------------
// Reading the messages. Each one is [uint64 size][payload], starting on an 8 byte offset, and the payload is the
// rewritten format string followed by the arguments (see plan_printfs()). This is the same as what
// shader_abort_message.c reads, cut down to the format strings rewrite_format() makes, so this file stands alone.

static uint64_t align_up(uint64_t value, uint64_t alignment) { return (value + alignment - 1) & ~(alignment - 1); }

// snprintf() style output, the length is always counted even when the buffer is full
typedef struct MessageWriter {
    char* pOut;
    size_t capacity;
    size_t length;
} MessageWriter;

static void writer_append(MessageWriter* pWriter, const char* pText, size_t count) {
    if (pWriter->pOut != NULL && pWriter->length < pWriter->capacity) {
        const size_t space = pWriter->capacity - pWriter->length;
        memcpy(pWriter->pOut + pWriter->length, pText, count < space ? count : space);
    }
    pWriter->length += count;
}

// Reads the arguments that follow the format string in the payload
typedef struct MessageArgReader {
    const uint8_t* pPayload;
    uint64_t size;
    uint64_t offset;
} MessageArgReader;

// Reads one 4 or 8 byte scalar, aligned to its own size. Returns false if it doesn't fit in the payload.
static bool read_scalar(MessageArgReader* pReader, uint64_t size, uint64_t* pBits) {
    const uint64_t offset = align_up(pReader->offset, size);
    if (offset > pReader->size || pReader->size - offset < size) {
        return false;
    }
    *pBits = 0;
    for (uint64_t i = 0; i < size; ++i) {
        *pBits |= (uint64_t)pReader->pPayload[offset + i] << (8 * i);  // little-endian
    }
    pReader->offset = offset + size;
    return true;
}

// One parsed "%[flags][width][.precision][vN][l]conversion"
typedef struct MessageSpecifier {
    char flags[6];  // the subset of "-+ #0" that was used, each once, null-terminated
    int width;      // 0 if not given
    int precision;  // -1 if not given
    int components;
    uint64_t size;  // bytes of each component, 4 or 8 ("l" and "p")
    char conversion;
} MessageSpecifier;

// Width and precision are clamped so a single value always fits in format_scalar()'s buffer
// (the longest is a 64-bit float with %f, 309 digits + the precision)
enum { kMaxWidthOrPrecision = 100 };

static const char* parse_number(const char* p, int* pValue) {
    int value = 0;
    while (*p >= '0' && *p <= '9') {
        if (value < kMaxWidthOrPrecision) {
            value = value * 10 + (*p - '0');
        }
        p++;
    }
    *pValue = value < kMaxWidthOrPrecision ? value : kMaxWidthOrPrecision;
    return p;
}

// |p| points at the character after the '%', the string is null-terminated. Returns where the specifier ends.
static const char* parse_specifier(const char* p, MessageSpecifier* pSpec) {
    memset(pSpec, 0, sizeof(*pSpec));
    pSpec->precision = -1;
    pSpec->components = 1;
    pSpec->size = 4;

    size_t flag_count = 0;
    while (*p != '\0' && strchr("-+ #0", *p) != NULL) {
        if (strchr(pSpec->flags, *p) == NULL) {
            pSpec->flags[flag_count++] = *p;
        }
        p++;
    }
    p = parse_number(p, &pSpec->width);
    if (*p == '.') {
        p = parse_number(p + 1, &pSpec->precision);
    }
    if (p[0] == 'v' && p[1] >= '2' && p[1] <= '4') {
        pSpec->components = p[1] - '0';
        p += 2;
    }
    if (*p == 'l') {
        pSpec->size = 8;
        p++;
    }
    pSpec->conversion = *p;
    if (pSpec->conversion == 'p') {
        pSpec->size = 8;
    }
    return *p != '\0' ? p + 1 : p;
}

// Builds the snprintf() format for |pSpec|. Width and precision are passed as "*" arguments, so the text from the
// buffer never goes into the format, and only flags that are well defined for the conversion are kept.
static void make_printf_format(const MessageSpecifier* pSpec, char* pOut, size_t outSize) {
    const char conversion = pSpec->conversion;
    const char* pLengthModifier = strchr("eEfFgGaA", conversion) != NULL ? "" : "ll";
    char flags[sizeof(pSpec->flags)] = {0};
    size_t count = 0;
    for (const char* f = pSpec->flags; *f != '\0'; ++f) {
        if (*f == '#' && strchr("diu", conversion) != NULL) {
            continue;  // '#' with d, i or u is undefined behavior in C
        }
        if ((*f == '+' || *f == ' ') && strchr("uxXo", conversion) != NULL) {
            continue;  // a sign only means something for a signed conversion, and not every C library ignores it
        }
        flags[count++] = *f;
    }
    snprintf(pOut, outSize, "%%%s*.*%s%c", flags, pLengthModifier, conversion);
}

// Some builds warn when snprintf() is not given a string literal (MSVC C4774, GCC/Clang -Wformat-nonliteral).
// It is safe here: make_printf_format() builds the format from known pieces.
// (Clang on Windows also defines _MSC_VER, so it is checked first.)
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-nonliteral"
#elif defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4774)
#endif

// Reads one component and appends it as text. Returns false if the payload ran out of data.
static bool format_scalar(const MessageSpecifier* pSpec, MessageArgReader* pReader, MessageWriter* pWriter) {
    uint64_t bits = 0;
    if (!read_scalar(pReader, pSpec->size, &bits)) {
        return false;
    }

    const char conversion = pSpec->conversion;
    char format[24];
    make_printf_format(pSpec, format, sizeof(format));
    char text[512];
    int length = 0;
    if (conversion == 'p') {
        length = snprintf(text, sizeof(text), "0x%llx", (unsigned long long)bits);
    } else if (strchr("eEfFgGaA", conversion) != NULL) {
        double value = 0.0;
        if (pSpec->size == 8) {
            memcpy(&value, &bits, sizeof(value));
        } else {
            const uint32_t bits32 = (uint32_t)bits;
            float value32 = 0.0f;
            memcpy(&value32, &bits32, sizeof(value32));
            value = (double)value32;
        }
        length = snprintf(text, sizeof(text), format, pSpec->width, pSpec->precision, value);
    } else if (conversion == 'd' || conversion == 'i') {
        int64_t value;
        if (pSpec->size == 8) {
            memcpy(&value, &bits, sizeof(value));
        } else {
            int32_t value32;
            const uint32_t bits32 = (uint32_t)bits;
            memcpy(&value32, &bits32, sizeof(value32));
            value = value32;
        }
        length = snprintf(text, sizeof(text), format, pSpec->width, pSpec->precision, (long long)value);
    } else {
        // u, x, X, o. A 32-bit value was zero-extended, so printing it as 64-bit gives the same text.
        length = snprintf(text, sizeof(text), format, pSpec->width, pSpec->precision, (unsigned long long)bits);
    }
    if (length > 0) {
        writer_append(pWriter, text, (size_t)length < sizeof(text) ? (size_t)length : sizeof(text) - 1);
    }
    return true;
}

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#elif defined(_MSC_VER)
#pragma warning(pop)
#endif

// Handles one "%..." specifier. |pFormat| points at the character after the '%'. Returns where to carry on from.
static const char* format_specifier(const char* pFormat, MessageArgReader* pReader, MessageWriter* pWriter) {
    if (*pFormat == '%') {
        writer_append(pWriter, "%", 1);
        return pFormat + 1;
    }
    MessageSpecifier spec;
    const char* pEnd = parse_specifier(pFormat, &spec);
    if (!is_conversion(spec.conversion)) {
        writer_append(pWriter, pFormat - 1, (size_t)(pEnd - (pFormat - 1)));  // printed as it was written
        return pEnd;
    }
    for (int i = 0; i < spec.components; ++i) {
        if (i != 0) {
            writer_append(pWriter, ", ", 2);
        }
        if (!format_scalar(&spec, pReader, pWriter)) {
            writer_append(pWriter, "<missing arg>", 13);
            break;
        }
    }
    return pEnd;
}

// Formats one payload like snprintf(). Returns the length the whole text needs, not counting the null terminator.
static size_t format_message(const uint8_t* pPayload, uint64_t size, char* pOut, size_t outSize) {
    MessageWriter writer = {pOut, outSize > 0 ? outSize - 1 : 0, 0};  // always leave room for the null terminator
    const char* pFormat = (const char*)pPayload;
    size_t format_length = 0;
    while (format_length < size && pFormat[format_length] != '\0') {
        format_length++;
    }
    if (format_length == size) {
        writer_append(&writer, pFormat, format_length);  // no null terminator, the data is corrupt
    } else {
        MessageArgReader reader = {pPayload, size, align_up(format_length + 1, 4)};
        const char* pEnd = pFormat + format_length;
        const char* c = pFormat;
        while (c < pEnd) {
            const char* pPercent = (const char*)memchr(c, '%', (size_t)(pEnd - c));
            if (pPercent == NULL) {
                writer_append(&writer, c, (size_t)(pEnd - c));
                break;
            }
            writer_append(&writer, c, (size_t)(pPercent - c));
            c = format_specifier(pPercent + 1, &reader, &writer);
        }
    }
    if (pOut != NULL && outSize > 0) {
        pOut[writer.length < outSize - 1 ? writer.length : outSize - 1] = '\0';
    }
    return writer.length;
}

bool shader_printf_read_messages(const void* pBuffer, VkDeviceSize bufferSize, ShaderPrintfCallback pCallback, void* pUserData) {
    const uint8_t* pBytes = (const uint8_t*)pBuffer;
    ShaderPrintfHeader header;
    memcpy(&header, pBytes, sizeof(header));
    const uint64_t capacity = (bufferSize - SHADER_PRINTF_HEADER_SIZE) & ~(uint64_t)7;
    const uint64_t total = header.messageDataSize <= capacity ? header.messageDataSize : capacity;  // never trust the GPU
    const uint8_t* pMessages = pBytes + SHADER_PRINTF_HEADER_SIZE;

    for (uint64_t offset = 0; offset + 8 <= total;) {
        uint64_t size;
        memcpy(&size, pMessages + offset, sizeof(size));
        if (size > total - offset - 8) {
            break;  // corrupt
        }
        const uint8_t* pPayload = pMessages + offset + 8;
        // 512 is just big enough for the usual message, so the common case doesn't allocate. A longer one is formatted
        // again into a heap buffer of the size format_message() returned, and is never cut off.
        char stack_text[512];
        char* pText = stack_text;
        const size_t needed = format_message(pPayload, size, stack_text, sizeof(stack_text));
        char* pHeap = NULL;
        if (needed >= sizeof(stack_text)) {
            pHeap = (char*)malloc(needed + 1);
            if (pHeap != NULL) {
                format_message(pPayload, size, pHeap, needed + 1);
                pText = pHeap;
            }  // else the text is truncated
        }
        if (pCallback != NULL) {
            pCallback(pText, pUserData);
        }
        free(pHeap);
        offset = align_up(offset + 8 + size, 8);
    }
    return header.requestedSize <= total;
}

void shader_printf_reset(void* pBuffer) { memset(pBuffer, 0, SHADER_PRINTF_HEADER_SIZE); }
