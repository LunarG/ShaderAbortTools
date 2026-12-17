// SPDX-FileCopyrightText: 2026 Spencer Fricke spencer@lunarg.com
// SPDX-License-Identifier: MIT

#include "shader_abort_soft.h"
#include <stdlib.h>
#include <string.h>

// From spirv.h
enum {
    kOpUndef = 1,
    kOpLine = 8,
    kOpExtension = 10,
    kOpExtInstImport = 11,
    kOpExtInst = 12,
    kOpMemoryModel = 14,
    kOpEntryPoint = 15,
    kOpCapability = 17,
    kOpTypeVoid = 19,
    kOpTypeBool = 20,
    kOpTypeInt = 21,
    kOpTypeFloat = 22,
    kOpTypeVector = 23,
    kOpTypeMatrix = 24,
    kOpTypeArray = 28,
    kOpTypeStruct = 30,
    kOpTypeForwardPointer = 39,
    kOpTypePointer = 32,
    kOpConstantTrue = 41,
    kOpConstantFalse = 42,
    kOpConstant = 43,
    kOpConstantComposite = 44,
    kOpConstantNull = 46,
    kOpSpecConstant = 50,
    kOpSpecConstantComposite = 51,
    kOpFunction = 54,
    kOpFunctionParameter = 55,
    kOpFunctionEnd = 56,
    kOpFunctionCall = 57,
    kOpVariable = 59,
    kOpLoad = 61,
    kOpStore = 62,
    kOpDecorate = 71,
    kOpMemberDecorate = 72,
    kOpGroupMemberDecorate = 75,
    kOpCompositeConstruct = 80,
    kOpCompositeExtract = 81,
    kOpCompositeInsert = 82,
    kOpCopyObject = 83,
    kOpSampledImage = 86,
    kOpBitcast = 124,
    kOpIAdd = 128,
    kOpIAddCarry = 149,
    kOpBitFieldInsert = 201,
    kOpLogicalAnd = 167,
    kOpLogicalNot = 168,
    kOpSelect = 169,
    kOpULessThanEqual = 178,
    kOpAtomicLoad = 227,
    kOpAtomicIAdd = 234,
    kOpAtomicUMax = 239,
    kOpPhi = 245,
    kOpLoopMerge = 246,
    kOpSelectionMerge = 247,
    kOpLabel = 248,
    kOpBranch = 249,
    kOpBranchConditional = 250,
    kOpSwitch = 251,
    kOpKill = 252,
    kOpReturn = 253,
    kOpReturnValue = 254,
    kOpNoLine = 317,
    kOpModuleProcessed = 330,
    kOpDecorateId = 332,
    kOpCopyLogical = 400,
    kOpTerminateInvocation = 4416,
    kOpAbortKHR = 5121,
    kOpConstantDataKHR = 5147,
    kOpSpecConstantDataKHR = 5148,
    kOpDecorateString = 5632,        // OpDecorateStringGOOGLE
    kOpMemberDecorateString = 5633,  // OpMemberDecorateStringGOOGLE
    kCapabilityAbortKHR = 5120,
    kCapabilityConstantDataKHR = 5146,
    kCapabilityPhysicalStorageBufferAddresses = 5347,
    kAddressingModelLogical = 0,
    kAddressingModelPhysicalStorageBuffer64 = 5348,
    kMemoryModelVulkan = 3,
    kStorageClassPrivate = 6,
    kStorageClassPhysicalStorageBuffer = 5349,
    kDecorationSpecId = 1,
    kDecorationRowMajor = 4,
    kDecorationArrayStride = 6,
    kDecorationMatrixStride = 7,
    kDecorationOffset = 35,
    kDecorationUTFEncodedKHR = 5145,
    kScopeDevice = 1,
    kScopeQueueFamily = 5,
    kMemoryAccessAligned = 2,
    kExecutionModelFragment = 4,
    kDebugScope = 23,  // NonSemantic.Shader.DebugInfo.100 (and .102)
    kDebugNoScope = 24,
    kDebugLine = 103,
    kDebugNoLine = 104,
};

enum {
    kSpirvVersion1_4 = 0x00010400,
    kSpirvVersion1_5 = 0x00010500,
    kSpirvVersion1_6 = 0x00010600,
    kMaxExtractPath = 19,           // OpCompositeExtract indices into a Message read at runtime, see child_source()
    kMaxIdBound = 0x3FFFFF,         // the SPIR-V universal limit, which the output has to stay under
    kMaxInstructionWords = 0xFFFF,  // the word count is 16 bits
    kMaxSampledImages = 16,         // OpSampledImage results kept across one split, see emit_block_start()
    kMaxNonSemanticSets = 8,
    kMaxConstantSlots = 1 << 28,  // the uint constant table, far more than the <id> bound allows
    kMaxOutputWords = 1 << 28,    // 1 GiB, so the size in bytes fits a 32-bit size_t
};

typedef struct Function {
    uint32_t id;
    uint32_t return_type;
    size_t begin;       // word offset of the OpFunction
    size_t end;         // word offset of the OpFunctionEnd
    uint32_t value_id;  // what a non-void function returns after an abort: a zero of its return type
    uint32_t fragment_entry_points;
    uint32_t other_entry_points;
} Function;

typedef struct MessageType {
    uint32_t type_id;         // OpAbortKHR's Message Type
    uint32_t payload_size;    // bytes
    uint32_t record_words;    // the 8 byte size + the payload, rounded up to 8 bytes, in uints
    bool fits;                // record_words * 4 <= capacity. A record that can never fit is only counted, not written
    uint32_t array_id;        // OpTypeArray of record_words uints, ArrayStride 4
    uint32_t pointer_id;      // OpTypePointer PhysicalStorageBuffer array_id
    uint32_t record_size_id;  // uint constant: record_words * 4
    uint32_t limit_id;        // uint constant: capacity - record_words * 4, the largest offset it can go at
} MessageType;

// One OpAbortKHR. The record it writes is an array of uints: constant bits are worked out here, and the code for the
// rest only has to put the runtime values into those words.
typedef struct AbortPlan {
    const MessageType* pType;
    uint32_t* pConstant;  // [record_words] the bits known when patching
    uint32_t* pIds;       // [record_words] OpConstant of each pConstant word
} AbortPlan;

// How to get the value of a part of the Message
enum { kSourceValue, kSourceZero, kSourceData, kSourceRuntime };
typedef struct Source {
    uint32_t kind;
    uint32_t id;     // kSourceValue: the <id> of the part. kSourceData: the OpConstantDataKHR. kSourceRuntime: the base.
    uint32_t type;   // the part's type, which only logically matches the Message Type's
    uint32_t index;  // kSourceData: the element
    uint32_t path_length;
    uint32_t path[kMaxExtractPath];  // kSourceRuntime: OpCompositeExtract indices from the base
} Source;

// A vector of 32 bits of an 8 or 16-bit type, to OpBitcast a narrow value to a uint
typedef struct NarrowVector {
    uint32_t scalar, count, vector;
    bool add;  // the module doesn't have it
} NarrowVector;

typedef struct ConstantSlot {
    uint32_t value, id;  // id 0 is an empty slot
} ConstantSlot;

// What scan_block() finds in a block
typedef struct Block {
    uint32_t call_count;  // calls to functions that may abort
    size_t loop_merge;    // word offset of its OpLoopMerge, 0 if it isn't a loop header
    size_t terminator;    // word offset of its last instruction
} Block;

typedef struct Patcher {
    const uint32_t* pWords;
    size_t word_count;
    uint32_t version;
    uint32_t bound;
    uint64_t address;
    uint32_t capacity;  // bytes for messages after the header

    // From reading the module
    uint32_t* pDefs;         // [bound] word offset of the instruction that defines an <id>, for the ones this file needs
    bool* pMayAbort;         // [bound] for function <id>s: has an OpAbortKHR, or calls a function that may
    uint32_t* pLabelMap;     // [bound] label of a split block -> label of the block that now has its terminator
    uint32_t* pContinue;     // [bound] label of a block in a continue construct -> header of the outermost such loop
    bool* pStartCheck;       // [bound] labels of blocks that start by checking the flag, for calls in a continue construct
    uint32_t* pNewContinue;  // [bound] loop header label -> label of the continue target made for it, see visit_loop()
    uint32_t* pBackEdge;     // [bound] label of the block that branches back to such a header -> the header
    // [bound] the size of a struct type + 1, 0 until type_size() works it out (0xFFFFFFFF for kTooBig). A struct's size
    // doesn't depend on where it is used, so it is only worked out once: a struct of N structs of N structs ... would
    // otherwise take N to the power of the depth.
    uint32_t* pStructSizes;
    size_t decoration_begin;
    size_t decoration_end;
    uint32_t memory_model;
    size_t types_begin;  // word offset of the first instruction after the annotations, where decorations are added
    bool has_psb_capability, has_psb_extension, has_terminate_extension;
    // AbortKHR, ConstantDataKHR, one of their extensions, or an OpConstantDataKHR
    bool declares_abort;
    uint32_t non_semantic_sets[kMaxNonSemanticSets];  // OpExtInstImport "NonSemantic.*"
    uint32_t non_semantic_set_count;
    uint32_t debug_info_set;  // OpExtInstImport "NonSemantic.Shader.DebugInfo.*", 0 if there is none
    bool need_flag;           // a function that may abort is called, so callers have to be told to return too
    uint32_t abort_count;
    Function* pFunctions;
    uint32_t function_count;
    MessageType* pMessageTypes;
    uint32_t message_type_count;
    AbortPlan* pAborts;  // [abort_count] in the order they are in the module
    uint32_t abort_index;
    NarrowVector narrow_vectors[8];
    uint32_t narrow_vector_count;

    // <id>s of what is added. The types are the module's own if it has them.
    uint32_t next_id;
    uint32_t uint_type, bool_type, uvec2_type;
    uint32_t carry_type;     // struct {uint, uint} for OpIAddCarry
    uint32_t uint_ptr_type;  // PhysicalStorageBuffer uint
    uint32_t zero_id, scope_id, capacity_id;
    uint32_t requested_address_id;        // uvec2 &header.requestedSize
    uint32_t written_address_id;          // uvec2 &header.messageDataSize
    uint32_t record_lo_id, record_hi_id;  // where the messages start
    uint32_t flag_id, true_id;            // Private bool "an abort happened"
    uint32_t bit_offset_ids[4];           // 0, 8, 16, 24 for OpBitFieldInsert, if a narrow value is only known at runtime
    uint32_t bit_count_ids[2];            // 8, 16
    ConstantSlot* pConstants;             // uint constants already added, so each value is added once
    uint32_t constant_mask;

    // The block being written, for what has to be written again at the start of each piece when it is split
    size_t line;                                    // word offset of the OpLine in effect, 0 if none
    size_t scope;                                   // word offset of the DebugScope or DebugNoScope in effect, 0 if none
    size_t debug_line;                              // word offset of the DebugLine or DebugNoLine in effect, 0 if none
    uint32_t sampled_images[kMaxSampledImages][2];  // OpSampledImage <id> in the module, <id> in the current piece
    size_t sampled_image_offsets[kMaxSampledImages];
    uint32_t sampled_image_count;

    // Output
    uint32_t* pOut;  // NULL while only counting
    size_t out_capacity;
    size_t out_count;
    uint32_t byte_type;  // the 8-bit type byte_constants[] are for
    uint32_t byte_constants[256];
    ShaderAbortSoftResult error;
} Patcher;

static uint32_t opcode_of(const uint32_t* pInst) { return pInst[0] & 0xFFFF; }
static uint32_t length_of(const uint32_t* pInst) { return pInst[0] >> 16; }

// Where the Result <id> is, for the instructions this file needs to look up. 0 for everything else.
// For an OpAbortKHR Message, these are every instruction that can make a struct or array.
static uint32_t result_id_word(uint32_t opcode) {
    if (opcode >= kOpTypeVoid && opcode < kOpTypeForwardPointer) {
        return 1;  // every core type, OpTypeVoid to OpTypePipe
    }
    switch (opcode) {
        case kOpLabel:
            return 1;
        case kOpUndef:
        case kOpExtInst:
        case kOpConstant:
        case kOpConstantComposite:
        case kOpConstantNull:
        case kOpSpecConstant:
        case kOpSpecConstantComposite:
        case kOpFunction:
        case kOpFunctionParameter:
        case kOpFunctionCall:
        case kOpLoad:
        case kOpCompositeConstruct:
        case kOpCompositeExtract:
        case kOpCompositeInsert:
        case kOpCopyObject:
        case kOpSelect:
        case kOpPhi:
        case kOpCopyLogical:
        case kOpConstantDataKHR:
        case kOpSpecConstantDataKHR:
            return 2;
        default:
            return 0;
    }
}

static const uint32_t* find_definition(const Patcher* p, uint32_t id) {
    const uint32_t offset = p->pDefs[id];
    return offset != 0 ? p->pWords + offset : NULL;
}

static uint32_t definition_opcode(const Patcher* p, uint32_t id) {
    const uint32_t* pInst = find_definition(p, id);
    return pInst != NULL ? opcode_of(pInst) : 0;
}

// The first literal of an OpMemberDecorate, or |fallback| if the member doesn't have that decoration.
// For a decoration with no literal, returns 1 if it is there.
static uint32_t find_member_decoration(const Patcher* p, uint32_t struct_id, uint32_t member, uint32_t decoration,
                                       uint32_t fallback) {
    for (size_t i = p->decoration_begin; i < p->decoration_end; i += length_of(p->pWords + i)) {
        const uint32_t* pInst = p->pWords + i;
        if (opcode_of(pInst) == kOpMemberDecorate && pInst[1] == struct_id && pInst[2] == member && pInst[3] == decoration) {
            return length_of(pInst) > 4 ? pInst[4] : 1;
        }
    }
    return fallback;
}

// The first literal of an OpDecorate, or |fallback|
static uint32_t find_decoration(const Patcher* p, uint32_t id, uint32_t decoration, uint32_t fallback) {
    for (size_t i = p->decoration_begin; i < p->decoration_end; i += length_of(p->pWords + i)) {
        const uint32_t* pInst = p->pWords + i;
        if (opcode_of(pInst) == kOpDecorate && pInst[1] == id && pInst[2] == decoration) {
            return length_of(pInst) > 3 ? pInst[3] : 1;
        }
    }
    return fallback;
}

// The length of an OpTypeArray. It is an OpConstant or OpSpecConstant, for which the default value is used.
static uint32_t array_length(const Patcher* p, const uint32_t* pArray) {
    const uint32_t* pLength = find_definition(p, pArray[3]);
    return pLength != NULL ? pLength[3] : 0;  // an OpSpecConstantOp isn't looked up
}

// Sizes stop growing here, so a big length or stride can't wrap around. Far past the largest record (about 256 KiB),
// so a type that can't be sized is given this size too, and is refused like a record that is too big.
static const uint64_t kTooBig = 1ull << 40;

static uint64_t multiply_size(uint64_t a, uint64_t b) { return a != 0 && b > kTooBig / a ? kTooBig : a * b; }

// Size in bytes of a type in the payload (the same as shader_abort_reflect.c), kTooBig if it can't be worked out.
// Only a struct can be 0 bytes. Matrix layout is a decoration on the struct member that holds the matrix, so that
// member is passed along.
static uint64_t type_size(const Patcher* p, uint32_t type_id, uint32_t parent_struct, uint32_t member) {
    const uint32_t* pInst = find_definition(p, type_id);
    if (pInst == NULL) {
        return kTooBig;  // a type from an extension
    }
    uint64_t size = 0;
    switch (opcode_of(pInst)) {
        case kOpTypeInt:
        case kOpTypeFloat:
            size = pInst[2] / 8;
            break;
        case kOpTypePointer:
            size = pInst[2] == kStorageClassPhysicalStorageBuffer ? 8 : 0;  // a buffer reference, see walk_scalar()
            break;
        case kOpTypeVector:
            size = multiply_size(pInst[3], type_size(p, pInst[2], 0, 0));
            break;
        case kOpTypeMatrix: {
            const uint32_t* pColumn = find_definition(p, pInst[2]);
            const uint32_t columns = pInst[3];
            const uint32_t rows = pColumn[3];
            const uint64_t component = type_size(p, pColumn[2], 0, 0);
            const bool row_major = find_member_decoration(p, parent_struct, member, kDecorationRowMajor, 0) != 0;
            const uint64_t tight = multiply_size(row_major ? columns : rows, component);
            const uint32_t stride = find_member_decoration(p, parent_struct, member, kDecorationMatrixStride, 0);
            size = multiply_size(row_major ? rows : columns, stride != 0 ? stride : tight);
            break;
        }
        case kOpTypeArray: {
            const uint64_t element = type_size(p, pInst[2], parent_struct, member);
            const uint32_t stride = find_decoration(p, type_id, kDecorationArrayStride, 0);
            size = multiply_size(array_length(p, pInst), stride != 0 ? stride : element);
            break;
        }
        case kOpTypeStruct: {
            // Worked out the first time it is reached
            const uint32_t cached = p->pStructSizes[type_id];
            if (cached != 0) {
                return cached == UINT32_MAX ? kTooBig : cached - 1;
            }
            // Ends where its last member ends, the members are not always in Offset order. Can't overflow: an
            // Offset is 32 bits, and a size at most kTooBig.
            for (uint32_t i = 0; i + 2 < length_of(pInst); ++i) {
                const uint64_t member_size = type_size(p, pInst[2 + i], type_id, i);
                const uint64_t end = find_member_decoration(p, type_id, i, kDecorationOffset, 0) + member_size;
                size = end > size ? end : size;
            }
            size = size < kTooBig ? size : kTooBig;
            p->pStructSizes[type_id] = size < UINT32_MAX - 1 ? (uint32_t)size + 1 : UINT32_MAX;
            return size;
        }
        default:
            break;
    }
    return size != 0 ? size : kTooBig;
}

// What comes before the types (sections 1 to 8 of the SPIR-V logical layout): capabilities, extensions, imports, the
// memory model, entry points, execution modes, debug instructions and annotations. A module's first type can be an
// extension's (OpTypeRayQueryKHR), so this is how the end of the annotations is found.
static bool is_preamble_opcode(uint32_t opcode) {
    return (opcode <= kOpCapability && opcode != kOpUndef && opcode != kOpLine && opcode != kOpExtInst) ||
           (opcode >= kOpDecorate && opcode <= kOpGroupMemberDecorate) ||
           (opcode >= kOpModuleProcessed && opcode <= kOpDecorateId) || opcode == kOpDecorateString ||
           opcode == kOpMemberDecorateString;
}

// The literal string at |first_word| starts with |pPrefix|, or is |pPrefix| if |whole|
static bool has_string(const uint32_t* pInst, uint32_t first_word, const char* pPrefix, bool whole) {
    const char* pString = (const char*)(pInst + first_word);
    return whole ? strcmp(pString, pPrefix) == 0 : strncmp(pString, pPrefix, strlen(pPrefix)) == 0;
}

// What is removed: OpCapability AbortKHR / ConstantDataKHR, OpExtension "SPV_KHR_abort" / "SPV_KHR_constant_data"
static bool is_abort_declaration(const uint32_t* pInst) {
    if (opcode_of(pInst) == kOpCapability) {
        return pInst[1] == kCapabilityAbortKHR || pInst[1] == kCapabilityConstantDataKHR;
    }
    return opcode_of(pInst) == kOpExtension &&
           (has_string(pInst, 1, "SPV_KHR_abort", true) || has_string(pInst, 1, "SPV_KHR_constant_data", true));
}

// An OpExtInst of a NonSemantic.* set, which only says something about the code (debug info) and changes nothing
static bool is_non_semantic(const Patcher* p, const uint32_t* pInst) {
    for (uint32_t i = 0; opcode_of(pInst) == kOpExtInst && i < p->non_semantic_set_count; ++i) {
        if (pInst[3] == p->non_semantic_sets[i]) return true;
    }
    return false;
}

// A NonSemantic.Shader.DebugInfo instruction, pInst[4] says which
static bool is_debug_info(const Patcher* p, const uint32_t* pInst) {
    return p->debug_info_set != 0 && opcode_of(pInst) == kOpExtInst && pInst[3] == p->debug_info_set;
}

// Whether an instruction at the start of a block stays in front of the flag check put there. An OpPhi has to, and line
// and debug info instructions are written again after the check anyway (emit_block_start()). Another non-semantic
// instruction (a debugPrintf) only stays when an OpPhi comes after it, so an invocation that aborted doesn't run it.
static bool stays_before_check(const Patcher* p, size_t offset) {
    for (size_t at = offset; at < p->word_count; at += length_of(p->pWords + at)) {
        const uint32_t* pInst = p->pWords + at;
        const uint32_t opcode = opcode_of(pInst);
        const bool debug = opcode == kOpLine || opcode == kOpNoLine || is_debug_info(p, pInst);
        if (opcode == kOpPhi || (at == offset && debug)) {
            return true;
        }
        if (!debug && !is_non_semantic(p, pInst)) {
            return false;
        }
    }
    return false;
}

static Function* find_function(Patcher* p, size_t offset) {
    for (uint32_t i = 0; i < p->function_count; ++i) {
        if (p->pFunctions[i].begin <= offset && offset < p->pFunctions[i].end) {
            return &p->pFunctions[i];
        }
    }
    return NULL;
}

static Function* find_function_by_id(Patcher* p, uint32_t id) {
    for (uint32_t i = 0; i < p->function_count; ++i) {
        if (p->pFunctions[i].id == id) return &p->pFunctions[i];
    }
    return NULL;
}

static bool calls_may_abort(const Patcher* p, const uint32_t* pInst) {
    return opcode_of(pInst) == kOpFunctionCall && p->pMayAbort[pInst[3]];
}

// If a type can have an OpConstantNull: everything made of bools, ints and floats. |pBudget| is how many types are left to
// look at, as structs of structs can be a lot of them.
static bool can_be_null(const Patcher* p, uint32_t type_id, uint32_t* pBudget) {
    const uint32_t* pInst = find_definition(p, type_id);
    if (pInst == NULL || *pBudget == 0) {
        return false;
    }
    --*pBudget;
    switch (opcode_of(pInst)) {
        case kOpTypeBool:
        case kOpTypeInt:
        case kOpTypeFloat:
            return true;
        case kOpTypeVector:
        case kOpTypeMatrix:
        case kOpTypeArray:
            return can_be_null(p, pInst[2], pBudget);
        case kOpTypeStruct:
            for (uint32_t i = 2; i < length_of(pInst); ++i) {
                if (!can_be_null(p, pInst[i], pBudget)) return false;
            }
            return true;
        default:
            return false;
    }
}

// From an OpLabel to the next OpLabel or OpFunctionEnd
static Block scan_block(const Patcher* p, size_t label) {
    Block block = {0, 0, label};
    size_t offset = label + length_of(p->pWords + label);
    while (offset < p->word_count) {
        const uint32_t* pInst = p->pWords + offset;
        const uint32_t opcode = opcode_of(pInst);
        if (opcode == kOpLabel || opcode == kOpFunctionEnd) {
            break;
        }
        if (calls_may_abort(p, pInst)) {
            block.call_count++;
        } else if (opcode == kOpLoopMerge) {
            block.loop_merge = offset;
        }
        block.terminator = offset;
        offset += length_of(pInst);
    }
    return block;
}

// The labels a terminator branches to, by index. 0 when there are no more.
static uint32_t branch_target(const Patcher* p, const uint32_t* pTerminator, uint32_t index) {
    const uint32_t opcode = opcode_of(pTerminator);
    const uint32_t length = length_of(pTerminator);
    uint32_t word = 0;
    if (opcode == kOpBranch) {
        word = index == 0 ? 1 : 0;
    } else if (opcode == kOpBranchConditional) {
        word = index < 2 ? 2 + index : 0;
    } else if (opcode == kOpSwitch) {
        // OpSwitch %selector %default (literal, label)*, a 64-bit selector has 2-word literals
        const uint32_t* pSelectorType = find_definition(p, find_definition(p, pTerminator[1])[1]);
        word = 2 + index * (pSelectorType[2] == 64 ? 3 : 2);
    }
    return word != 0 && word < length ? pTerminator[word] : 0;
}

static void push_block(Patcher* p, uint32_t label, uint32_t header, uint32_t merge, uint32_t* pBlocks, uint32_t* pCount) {
    if (label != header && label != merge && definition_opcode(p, label) == kOpLabel && p->pContinue[label] == 0) {
        p->pContinue[label] = header;
        pBlocks[(*pCount)++] = label;
    }
}

// Finds the continue construct of a loop: every block reachable from the continue target without going through the loop
// header or the merge block. A block that is already marked is in the continue construct of an outer loop, which is the
// one that counts.
//
// A return isn't allowed in a continue construct, so a call in it can't be followed by a check. That isn't only a call in
// a for loop's increment or a do-while's condition: spirv-opt merges the loop's body into it when there is nothing
// between the two, so it can be the whole loop. When there is only one branch to the continue target (so no "continue"
// statements), it and what follows can just as well be the end of the body: the loop gets a new continue target that only
// branches back to the header, and nothing is left in the continue construct.
static void visit_loop(Patcher* p, const uint32_t* pLoopMerge, uint32_t header, uint32_t* pBlocks) {
    const uint32_t merge = pLoopMerge[1];
    const uint32_t target = pLoopMerge[2];
    uint32_t count = 0, call_count = 0;
    uint32_t back_edge = 0, back_edge_count = 0;
    push_block(p, target, header, merge, pBlocks, &count);
    for (uint32_t b = 0; b < count; ++b) {
        const Block block = scan_block(p, p->pDefs[pBlocks[b]]);
        const uint32_t* pTerminator = p->pWords + block.terminator;
        call_count += block.call_count;
        uint32_t label;
        for (uint32_t i = 0; (label = branch_target(p, pTerminator, i)) != 0; ++i) {
            push_block(p, label, header, merge, pBlocks, &count);
            if (label == header) {
                back_edge = pBlocks[b];
                back_edge_count += opcode_of(pTerminator) == kOpSwitch ? 2 : 1;  // a switch isn't rewritten
            }
        }
    }
    const Function* pFunction = find_function(p, p->pDefs[header]);
    if (call_count == 0 || back_edge_count != 1) {
        return;
    }
    uint32_t branches_to_target = 0;
    for (size_t offset = pFunction->begin; offset < pFunction->end; offset += length_of(p->pWords + offset)) {
        const uint32_t* pInst = p->pWords + offset;
        if (opcode_of(pInst) == kOpLabel && p->pContinue[pInst[1]] != header) {
            const uint32_t* pTerminator = p->pWords + scan_block(p, offset).terminator;
            uint32_t label;
            for (uint32_t i = 0; (label = branch_target(p, pTerminator, i)) != 0; ++i) {
                branches_to_target += label == target;
            }
        }
    }
    if (branches_to_target == 1) {
        for (uint32_t b = 0; b < count; ++b) {
            p->pContinue[pBlocks[b]] = 0;
        }
        p->pNewContinue[header] = p->next_id++;
        p->pBackEdge[back_edge] = header;
    }
}

// For a call that is still in the continue construct of the loop with this header: an invocation that aborted in it gets to
// the end of the construct, and goes from there to the loop's header, or to its merge block ("do { } while (f());", and
// what spirv-opt makes of a for loop). Both start by checking the flag. The merge block can't be in the continue construct
// of an outer loop, as the outer loop's continue target would then be in this loop (spirv-val checks it).
static void add_start_checks(Patcher* p, uint32_t header) {
    if (header == 0) {
        return;
    }
    p->pStartCheck[header] = true;
    const size_t loop_merge = scan_block(p, p->pDefs[header]).loop_merge;
    const uint32_t merge = loop_merge != 0 ? p->pWords[loop_merge + 1] : 0;
    if (definition_opcode(p, merge) == kOpLabel && p->pContinue[merge] == 0) {
        p->pStartCheck[merge] = true;
    }
}

// Everything that is needed from the module before writing anything
static ShaderAbortSoftResult read_module(Patcher* p) {
    // 1st pass: count what to allocate
    for (size_t offset = 5; offset < p->word_count; offset += length_of(p->pWords + offset)) {
        const uint32_t* pInst = p->pWords + offset;
        const uint32_t opcode = opcode_of(pInst);
        p->function_count += opcode == kOpFunction;
        p->abort_count += opcode == kOpAbortKHR;
        // spirv-opt can remove every abort and leave these, which a device without the extensions can't load either
        p->declares_abort |= opcode == kOpConstantDataKHR || opcode == kOpSpecConstantDataKHR || is_abort_declaration(pInst);
    }
    if (p->abort_count == 0 && !p->declares_abort) {
        return SHADER_ABORT_SOFT_SUCCESS;  // copied as is
    }

    p->pDefs = (uint32_t*)calloc(p->bound, sizeof(uint32_t));
    p->pMayAbort = (bool*)calloc(p->bound, sizeof(bool));
    p->pLabelMap = (uint32_t*)calloc(p->bound, sizeof(uint32_t));
    p->pContinue = (uint32_t*)calloc(p->bound, sizeof(uint32_t));
    p->pStartCheck = (bool*)calloc(p->bound, sizeof(bool));
    p->pNewContinue = (uint32_t*)calloc(p->bound, sizeof(uint32_t));
    p->pBackEdge = (uint32_t*)calloc(p->bound, sizeof(uint32_t));
    p->pStructSizes = (uint32_t*)calloc(p->bound, sizeof(uint32_t));
    // At least 1 of each: calloc(0) can return NULL
    p->pFunctions = (Function*)calloc(p->function_count + 1, sizeof(Function));
    p->pMessageTypes = (MessageType*)calloc(p->abort_count + 1, sizeof(MessageType));
    p->pAborts = (AbortPlan*)calloc(p->abort_count + 1, sizeof(AbortPlan));
    if (!p->pDefs || !p->pMayAbort || !p->pLabelMap || !p->pContinue || !p->pStartCheck || !p->pNewContinue || !p->pBackEdge ||
        !p->pStructSizes || !p->pFunctions || !p->pMessageTypes || !p->pAborts) {
        return SHADER_ABORT_SOFT_ERROR_OUT_OF_MEMORY;
    }

    // 2nd pass: definitions, capabilities, functions and aborts
    uint32_t function_count = 0, abort_count = 0;
    for (size_t offset = 5; offset < p->word_count; offset += length_of(p->pWords + offset)) {
        const uint32_t* pInst = p->pWords + offset;
        const uint32_t opcode = opcode_of(pInst);
        const uint32_t length = length_of(pInst);

        const uint32_t result_word = result_id_word(opcode);
        if (result_word != 0) {
            p->pDefs[pInst[result_word]] = (uint32_t)offset;
        } else if (p->types_begin != 0 && length > 2 && definition_opcode(p, pInst[1]) == kOpTypeInt && p->pDefs[pInst[2]] == 0) {
            p->pDefs[pInst[2]] = (uint32_t)offset;  // any other instruction that makes an int, it can be an OpSwitch Selector
        }

        if (opcode == kOpCapability) {
            p->has_psb_capability |= pInst[1] == kCapabilityPhysicalStorageBufferAddresses;
        } else if (opcode == kOpExtension) {
            p->has_psb_extension |= has_string(pInst, 1, "SPV_KHR_physical_storage_buffer", true);
            p->has_terminate_extension |= has_string(pInst, 1, "SPV_KHR_terminate_invocation", true);
        } else if (opcode == kOpExtInstImport && has_string(pInst, 2, "NonSemantic.", false)) {
            if (p->non_semantic_set_count < kMaxNonSemanticSets) {
                p->non_semantic_sets[p->non_semantic_set_count++] = pInst[1];
            }
            if (has_string(pInst, 2, "NonSemantic.Shader.DebugInfo.", false)) {  // .100, glslang also writes .102
                p->debug_info_set = pInst[1];
            }
        } else if (opcode == kOpMemoryModel) {
            if (pInst[1] != kAddressingModelLogical && pInst[1] != kAddressingModelPhysicalStorageBuffer64) {
                return SHADER_ABORT_SOFT_ERROR_UNSUPPORTED;  // Kernel addressing
            }
            p->memory_model = pInst[2];
        } else if (opcode == kOpDecorate || opcode == kOpMemberDecorate) {
            if (p->decoration_begin == 0) {
                p->decoration_begin = offset;
            }
            p->decoration_end = offset + length;
        }
        if (p->types_begin == 0 && !is_preamble_opcode(opcode)) {
            p->types_begin = offset;
        }
        if (opcode == kOpTypeBool) {
            p->bool_type = pInst[1];
        } else if (opcode == kOpTypeInt && pInst[2] == 32 && pInst[3] == 0) {
            p->uint_type = pInst[1];
        } else if (opcode == kOpTypeVector && p->uint_type != 0 && pInst[2] == p->uint_type && pInst[3] == 2) {
            p->uvec2_type = pInst[1];
        } else if (opcode == kOpFunction) {
            Function* pFunction = &p->pFunctions[function_count++];
            pFunction->id = pInst[2];
            pFunction->return_type = pInst[1];
            pFunction->begin = offset;
        } else if (opcode == kOpFunctionEnd) {
            p->pFunctions[function_count - 1].end = offset;
        } else if (opcode == kOpAbortKHR) {
            p->pMayAbort[p->pFunctions[function_count - 1].id] = true;

            uint32_t m = 0;
            while (m < p->message_type_count && p->pMessageTypes[m].type_id != pInst[1]) m++;
            if (m == p->message_type_count) {
                // Every decoration and type is before the first function, so the size can be worked out already
                MessageType* pType = &p->pMessageTypes[p->message_type_count++];
                pType->type_id = pInst[1];
                const uint64_t payload_size = type_size(p, pInst[1], 0, 0);
                // The record is one OpCompositeConstruct, so it has to fit in an instruction: a payload of up to
                // 262,120 bytes, past the 64 KiB maxShaderAbortMessageSize a device has to support. A Message Type
                // that can't be sized is kTooBig, so it is refused here too.
                const uint64_t record_words = (8 + payload_size + 7) / 8 * 2;
                if (record_words + 3 > kMaxInstructionWords) {
                    return SHADER_ABORT_SOFT_ERROR_UNSUPPORTED;
                }
                pType->payload_size = (uint32_t)payload_size;
                pType->record_words = (uint32_t)record_words;
                pType->fits = pType->record_words * 4 <= p->capacity;
            }
            p->pAborts[abort_count++].pType = &p->pMessageTypes[m];
        }
    }

    // An entry point function that only Fragment entry points use discards the fragment instead of returning
    for (size_t offset = 5; offset < p->types_begin; offset += length_of(p->pWords + offset)) {
        const uint32_t* pInst = p->pWords + offset;
        if (opcode_of(pInst) == kOpEntryPoint) {
            Function* pFunction = find_function_by_id(p, pInst[2]);
            pFunction->fragment_entry_points += pInst[1] == kExecutionModelFragment;
            pFunction->other_entry_points += pInst[1] != kExecutionModelFragment;
        }
    }

    // Functions that call a function that may abort, may abort too
    for (bool changed = true; changed;) {
        changed = false;
        for (size_t offset = 5; offset < p->word_count; offset += length_of(p->pWords + offset)) {
            const uint32_t* pInst = p->pWords + offset;
            if (calls_may_abort(p, pInst)) {
                p->need_flag = true;
                const Function* pCaller = find_function(p, offset);
                if (!p->pMayAbort[pCaller->id]) {
                    p->pMayAbort[pCaller->id] = true;
                    changed = true;
                }
            }
        }
    }
    if (!p->need_flag) {
        return SHADER_ABORT_SOFT_SUCCESS;
    }

    // Loops are in the order of their headers, so an outer loop is marked before the loops inside it
    uint32_t* pBlocks = (uint32_t*)malloc(p->bound * sizeof(uint32_t));
    if (pBlocks == NULL) {
        return SHADER_ABORT_SOFT_ERROR_OUT_OF_MEMORY;
    }
    uint32_t label = 0;
    for (size_t offset = 5; offset < p->word_count; offset += length_of(p->pWords + offset)) {
        const uint32_t* pInst = p->pWords + offset;
        if (opcode_of(pInst) == kOpLabel) {
            label = pInst[1];
        } else if (opcode_of(pInst) == kOpLoopMerge) {
            visit_loop(p, pInst, label, pBlocks);
        }
    }
    free(pBlocks);
    for (size_t offset = 5; offset < p->word_count; offset += length_of(p->pWords + offset)) {
        const uint32_t* pInst = p->pWords + offset;
        if (opcode_of(pInst) == kOpLabel) {
            label = pInst[1];
        } else if (calls_may_abort(p, pInst)) {
            add_start_checks(p, p->pContinue[label]);
        }
    }
    return SHADER_ABORT_SOFT_SUCCESS;
}

static uint32_t new_id(Patcher* p) { return p->next_id++; }

static void put(Patcher* p, uint32_t word) {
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

// Leaves the function. A fragment shader's entry point discards the fragment instead: returning would write its
// outputs as they are, and an entry point that writes FragDepth has to write it on every path that doesn't discard
// (VUID-VkPipelineShaderStageCreateInfo-stage-06685).
static void emit_return(Patcher* p, const Function* pFunction) {
    if (pFunction->value_id != 0) {
        emit1(p, kOpReturnValue, pFunction->value_id);
    } else if (pFunction->fragment_entry_points > 0 && pFunction->other_entry_points == 0) {
        const bool terminate = p->version >= kSpirvVersion1_6 || p->has_terminate_extension;
        emit_words(p, terminate ? kOpTerminateInvocation : kOpKill, NULL, 0);  // OpKill is deprecated in SPIR-V 1.6
    } else {
        emit_words(p, kOpReturn, NULL, 0);
    }
}

// Copies an instruction with a new Result <id> (word 2), and returns it
static uint32_t copy_with_new_id(Patcher* p, const uint32_t* pInst) {
    const uint32_t id = new_id(p);
    for (uint32_t i = 0; i < length_of(pInst); ++i) {
        put(p, i == 2 ? id : pInst[i]);
    }
    return id;
}

// What a piece of a split block needs at its start that it would otherwise lose: the OpLine and the DebugScope and
// DebugLine in effect, which only last to the end of a block, and the OpSampledImages its instructions use, which
// have to be in the same block (each gets a new <id>, see copy_instruction_remapped()).
static void emit_block_start(Patcher* p) {
    if (p->line != 0) {
        copy_instruction(p, p->pWords + p->line);
    }
    if (p->scope != 0) {
        copy_with_new_id(p, p->pWords + p->scope);
    }
    if (p->debug_line != 0) {
        copy_with_new_id(p, p->pWords + p->debug_line);
    }
    for (uint32_t i = 0; i < p->sampled_image_count; ++i) {
        p->sampled_images[i][1] = copy_with_new_id(p, p->pWords + p->sampled_image_offsets[i]);
    }
}

// Copies an instruction of a block that was split. One that takes an OpSampledImage from an earlier piece (as its
// first operand after the Result <id>, like every OpImageSample* and OpImage) takes the one made for this piece.
static void copy_instruction_remapped(Patcher* p, const uint32_t* pInst) {
    if (p->sampled_image_count == 0) {
        copy_instruction(p, pInst);
        return;
    }
    const uint32_t length = length_of(pInst);
    // Word 1 is the Result Type if there is one, else it can be a literal
    const uint32_t* pType = length > 3 && pInst[1] < p->bound ? find_definition(p, pInst[1]) : NULL;
    const bool has_type = pType != NULL && opcode_of(pType) >= kOpTypeVoid && opcode_of(pType) <= kOpTypeForwardPointer;
    for (uint32_t w = 0; w < length; ++w) {
        uint32_t word = pInst[w];
        for (uint32_t i = 0; has_type && w == 3 && i < p->sampled_image_count; ++i) {
            if (word == p->sampled_images[i][0]) word = p->sampled_images[i][1];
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

// Types, constants and variables, added just before the first function. The types are the module's own if it has them.
static void emit_globals(Patcher* p) {
    if (p->uint_type == 0) {
        p->uint_type = new_id(p);
        emit3(p, kOpTypeInt, p->uint_type, 32, 0);
    }
    if (p->bool_type == 0) {
        p->bool_type = new_id(p);
        emit1(p, kOpTypeBool, p->bool_type);
    }
    if (p->uvec2_type == 0) {
        p->uvec2_type = new_id(p);
        emit3(p, kOpTypeVector, p->uvec2_type, p->uint_type, 2);
    }
    for (uint32_t i = 0; i < p->narrow_vector_count; ++i) {
        const NarrowVector* pVector = &p->narrow_vectors[i];
        if (pVector->add) {
            emit3(p, kOpTypeVector, pVector->vector, pVector->scalar, pVector->count);
        }
    }
    p->carry_type = new_id(p);
    p->uint_ptr_type = new_id(p);
    emit3(p, kOpTypeStruct, p->carry_type, p->uint_type, p->uint_type);
    emit3(p, kOpTypePointer, p->uint_ptr_type, kStorageClassPhysicalStorageBuffer, p->uint_type);

    // Device scope needs another capability with the Vulkan memory model, QueueFamily doesn't
    p->scope_id = emit_constant(p, p->memory_model == kMemoryModelVulkan ? kScopeQueueFamily : kScopeDevice);
    p->zero_id = emit_constant(p, 0);
    p->capacity_id = emit_constant(p, p->capacity);
    const uint64_t requested = p->address + offsetof(ShaderAbortSoftHeader, requestedSize);
    const uint64_t written = p->address + offsetof(ShaderAbortSoftHeader, messageDataSize);
    const uint64_t records = p->address + SHADER_ABORT_SOFT_HEADER_SIZE;
    // Not shared with other constants, so the output size doesn't depend on the address
    p->requested_address_id = emit_address_uvec2(p, requested);
    p->written_address_id = emit_address_uvec2(p, written);
    p->record_lo_id = emit_address(p, records);
    p->record_hi_id = emit_address(p, records >> 32);
    if (p->narrow_vector_count > 0) {
        for (uint32_t i = 0; i < 4; ++i) {
            p->bit_offset_ids[i] = emit_constant(p, i * 8);
        }
        p->bit_count_ids[0] = emit_constant(p, 8);
        p->bit_count_ids[1] = emit_constant(p, 16);
    }
    for (uint32_t m = 0; m < p->message_type_count; ++m) {
        MessageType* pType = &p->pMessageTypes[m];
        emit3(p, kOpTypeArray, pType->array_id, p->uint_type, emit_constant(p, pType->record_words));
        pType->pointer_id = new_id(p);
        emit3(p, kOpTypePointer, pType->pointer_id, kStorageClassPhysicalStorageBuffer, pType->array_id);
        pType->record_size_id = emit_constant(p, pType->record_words * 4);
        if (pType->fits) {
            pType->limit_id = emit_constant(p, p->capacity - pType->record_words * 4);
        }
    }
    for (uint32_t a = 0; a < p->abort_count; ++a) {
        const AbortPlan* pPlan = &p->pAborts[a];
        for (uint32_t i = 0; pPlan->pType->fits && i < pPlan->pType->record_words; ++i) {
            pPlan->pIds[i] = emit_constant(p, pPlan->pConstant[i]);
        }
    }

    if (p->need_flag) {
        const uint32_t flag_ptr_type = new_id(p), false_id = new_id(p);
        p->true_id = new_id(p);
        emit3(p, kOpTypePointer, flag_ptr_type, kStorageClassPrivate, p->bool_type);
        emit2(p, kOpConstantTrue, p->bool_type, p->true_id);
        emit2(p, kOpConstantFalse, p->bool_type, false_id);
        emit4(p, kOpVariable, flag_ptr_type, p->flag_id, kStorageClassPrivate, false_id);  // flag_id is from before
    }
    for (uint32_t f = 0; f < p->function_count; ++f) {
        Function* pFunction = &p->pFunctions[f];
        if (p->pMayAbort[pFunction->id] && definition_opcode(p, pFunction->return_type) != kOpTypeVoid) {
            // A caller that is in a continue construct can still use this value before the flag is checked, so it is a
            // zero and not an OpUndef, which could be any index or any side of a branch
            uint32_t budget = 4096;
            const bool null = can_be_null(p, pFunction->return_type, &budget);
            pFunction->value_id = new_id(p);
            emit2(p, null ? kOpConstantNull : kOpUndef, pFunction->return_type, pFunction->value_id);
        }
    }
}

// OpConstantDataKHR becomes an OpConstantComposite of OpConstants, so the device doesn't need VK_KHR_shader_constant_data
static void emit_constant_data(Patcher* p, const uint32_t* pInst) {
    // An array of 8, 16, 32 or 64-bit ints, with exactly the data words they need
    const uint32_t* pArray = find_definition(p, pInst[1]);
    const uint32_t* pElement = find_definition(p, pArray[2]);
    const uint32_t element_type = pArray[2];
    const uint32_t width = pElement[2];
    const bool is_signed = pElement[3] != 0;
    const uint32_t count = array_length(p, pArray);
    const uint32_t* pData = pInst + 3;
    if ((uint64_t)count + 3 > kMaxInstructionWords) {
        p->error = SHADER_ABORT_SOFT_ERROR_UNSUPPORTED;  // more than 65532 elements don't fit in an OpConstantComposite
        return;
    }

    uint32_t* pElements = (uint32_t*)malloc((count ? count : 1) * sizeof(uint32_t));
    if (pElements == NULL) {
        p->error = SHADER_ABORT_SOFT_ERROR_OUT_OF_MEMORY;
        return;
    }
    if (p->byte_type != element_type) {
        p->byte_type = element_type;
        memset(p->byte_constants, 0, sizeof(p->byte_constants));
    }
    for (uint32_t i = 0; i < count; ++i) {
        if (width == 64) {
            pElements[i] = new_id(p);
            emit4(p, kOpConstant, element_type, pElements[i], pData[i * 2], pData[i * 2 + 1]);
            continue;
        }
        const uint32_t bit = i * width;
        const uint32_t mask = width == 32 ? 0xFFFFFFFFu : (1u << width) - 1;
        uint32_t value = (pData[bit / 32] >> (bit % 32)) & mask;
        if (width == 8 && p->byte_constants[value] != 0) {
            pElements[i] = p->byte_constants[value];  // strings repeat a lot of bytes
            continue;
        }
        pElements[i] = new_id(p);
        if (width == 8) {
            p->byte_constants[value] = pElements[i];
        }
        if (is_signed && width < 32 && (value >> (width - 1)) != 0) {
            value |= ~mask;  // a literal narrower than 32 bits is sign extended for a signed type
        }
        emit3(p, kOpConstant, element_type, pElements[i], value);
    }
    put(p, ((count + 3) << 16) | kOpConstantComposite);
    put(p, pInst[1]);
    put(p, pInst[2]);
    for (uint32_t i = 0; i < count; ++i) {
        put(p, pElements[i]);
    }
    free(pElements);
}

static Source value_source(const Patcher* p, uint32_t id, uint32_t type) {
    Source source;
    memset(&source, 0, sizeof(source));
    const uint32_t opcode = definition_opcode(p, id);
    source.kind = opcode == kOpConstantNull || opcode == kOpUndef ? kSourceZero : kSourceValue;
    source.id = id;
    source.type = type;
    return source;
}

// Part |index| of a composite with |count| parts. Followed through the instructions that made it while they say what
// each part is, and an OpCompositeExtract from there on.
static Source child_source(Patcher* p, const Source* pParent, uint32_t index, uint32_t count, uint32_t type) {
    Source child = *pParent;
    child.type = type;
    if (pParent->kind == kSourceValue) {
        const uint32_t* pDef = find_definition(p, pParent->id);
        const uint32_t opcode = pDef != NULL ? opcode_of(pDef) : 0;
        if ((opcode == kOpCompositeConstruct || opcode == kOpConstantComposite) && length_of(pDef) == 3 + count) {
            return value_source(p, pDef[3 + index], type);  // one constituent per part, not a vector of vectors
        }
        if (opcode == kOpConstantDataKHR || opcode == kOpSpecConstantDataKHR) {
            child.kind = kSourceData;
            child.index = index;
            return child;
        }
        child.kind = kSourceRuntime;
        child.path_length = 0;
    }
    if (child.kind == kSourceRuntime) {
        if (child.path_length == sizeof(child.path) / sizeof(child.path[0])) {
            p->error = SHADER_ABORT_SOFT_ERROR_UNSUPPORTED;
            return child;
        }
        child.path[child.path_length++] = index;
    }
    return child;
}

static uint32_t narrow_vector(Patcher* p, uint32_t scalar, uint32_t count) {
    for (uint32_t i = 0; i < p->narrow_vector_count; ++i) {
        if (p->narrow_vectors[i].scalar == scalar) return p->narrow_vectors[i].vector;
    }
    if (p->narrow_vector_count == sizeof(p->narrow_vectors) / sizeof(p->narrow_vectors[0])) {
        p->error = SHADER_ABORT_SOFT_ERROR_UNSUPPORTED;
        return 0;
    }
    NarrowVector* pVector = &p->narrow_vectors[p->narrow_vector_count++];
    pVector->scalar = scalar;
    pVector->count = count;
    // A second OpTypeVector of the same type isn't allowed, so use the module's own if it has one
    for (size_t offset = p->types_begin; offset < p->word_count; offset += length_of(p->pWords + offset)) {
        const uint32_t* pInst = p->pWords + offset;
        if (opcode_of(pInst) == kOpFunction) break;
        if (opcode_of(pInst) == kOpTypeVector && pInst[2] == scalar && pInst[3] == count) {
            pVector->vector = pInst[1];
            return pVector->vector;
        }
    }
    pVector->vector = new_id(p);
    pVector->add = true;
    return pVector->vector;
}

// One int or float of the Message at byte |offset| of the payload. Planning folds a known value into pConstant, and
// the code for one only known at runtime is emitted into pWords.
static void walk_scalar(Patcher* p, const AbortPlan* pPlan, uint32_t* pWords, const uint32_t* pType, uint32_t offset,
                        const Source* pSource) {
    const uint32_t type = pType[1];
    // A buffer reference is its 64-bit address (PhysicalStorageBuffer64 addressing), and it can be bitcast to a uvec2
    // like a 64-bit value. glslang puts the pointer itself in the message, for %p.
    const uint32_t width = opcode_of(pType) == kOpTypePointer ? 64 : pType[2];
    const uint32_t word = 2 + offset / 4;  // after the 64-bit size
    const uint32_t shift = (offset % 4) * 8;
    const bool aligned = width == 8 || (width == 16 && offset % 2 == 0) || ((width == 32 || width == 64) && offset % 4 == 0);
    if (!aligned || word + (width == 64) >= pPlan->pType->record_words) {
        p->error = SHADER_ABORT_SOFT_ERROR_UNSUPPORTED;
        return;
    }
    const uint32_t* pDef = pSource->kind == kSourceRuntime ? NULL : find_definition(p, pSource->id);
    bool known = true;
    uint64_t bits = 0;
    if (pSource->kind == kSourceData) {
        const uint64_t bit = (uint64_t)pSource->index * width;
        bits = width == 64 ? pDef[3 + bit / 32] | (uint64_t)pDef[4 + bit / 32] << 32 : pDef[3 + bit / 32] >> (bit % 32);
    } else if (pSource->kind == kSourceValue && pDef != NULL && opcode_of(pDef) == kOpConstant) {
        bits = pDef[3] | (width == 64 ? (uint64_t)pDef[4] << 32 : 0);
    } else if (pSource->kind != kSourceZero) {
        known = false;  // an OpSpecConstant is in here too, it can be changed when the pipeline is made
    }

    if (pWords == NULL) {  // planning
        if (known) {
            const uint64_t mask = width == 64 ? ~0ull : (1ull << width) - 1;
            pPlan->pConstant[word] |= (uint32_t)((bits & mask) << shift);
            if (width == 64) pPlan->pConstant[word + 1] = (uint32_t)(bits >> 32);
        } else if (width < 32) {
            narrow_vector(p, type, 32 / width);
        }
        return;
    }
    if (known) {
        return;
    }
    uint32_t value = pSource->id;
    if (pSource->kind == kSourceRuntime && pSource->path_length > 0) {
        value = new_id(p);
        put(p, ((4 + pSource->path_length) << 16) | kOpCompositeExtract);
        put(p, type);
        put(p, value);
        put(p, pSource->id);
        for (uint32_t i = 0; i < pSource->path_length; ++i) {
            put(p, pSource->path[i]);
        }
    }
    if (width == 32) {
        if (type != p->uint_type) {
            const uint32_t cast = new_id(p);
            emit3(p, kOpBitcast, p->uint_type, cast, value);
            value = cast;
        }
        pWords[word] = value;
    } else if (width == 64) {
        const uint32_t halves = new_id(p);
        pWords[word] = new_id(p);
        pWords[word + 1] = new_id(p);
        emit3(p, kOpBitcast, p->uvec2_type, halves, value);
        emit4(p, kOpCompositeExtract, p->uint_type, pWords[word], halves, 0);
        emit4(p, kOpCompositeExtract, p->uint_type, pWords[word + 1], halves, 1);
    } else {
        // An 8 or 16-bit type may have no OpBitcast to a uint of its own size, so it is repeated to fill 32 bits
        const uint32_t vector = new_id(p), cast = new_id(p), inserted = new_id(p);
        put(p, ((3 + 32 / width) << 16) | kOpCompositeConstruct);
        put(p, narrow_vector(p, type, 32 / width));
        put(p, vector);
        for (uint32_t i = 0; i < 32 / width; ++i) {
            put(p, value);
        }
        emit3(p, kOpBitcast, p->uint_type, cast, vector);
        emit6(p, kOpBitFieldInsert, p->uint_type, inserted, pWords[word], cast, p->bit_offset_ids[offset % 4],
              p->bit_count_ids[width == 16]);
        pWords[word] = inserted;
    }
}

// Visits every scalar of the Message, laid out as the Message Type says
static void walk_message(Patcher* p, const AbortPlan* pPlan, uint32_t* pWords, uint32_t type, uint32_t parent_struct,
                         uint32_t member, uint32_t offset, const Source* pSource) {
    const uint32_t* pType = find_definition(p, type);
    const uint32_t* pSrc = find_definition(p, pSource->type);
    if (p->error != SHADER_ABORT_SOFT_SUCCESS) {
        return;
    }
    if (pType == NULL || pSrc == NULL) {
        p->error = SHADER_ABORT_SOFT_ERROR_UNSUPPORTED;  // a type from an extension
        return;
    }
    switch (opcode_of(pType)) {
        case kOpTypePointer:
            if (pType[2] != kStorageClassPhysicalStorageBuffer) {
                p->error = SHADER_ABORT_SOFT_ERROR_UNSUPPORTED;
                break;
            }
            walk_scalar(p, pPlan, pWords, pType, offset, pSource);  // a buffer reference
            break;
        case kOpTypeInt:
        case kOpTypeFloat:
            walk_scalar(p, pPlan, pWords, pType, offset, pSource);
            break;
        case kOpTypeVector: {
            const uint32_t component = (uint32_t)type_size(p, pType[2], 0, 0);
            for (uint32_t i = 0; i < pType[3] && p->error == SHADER_ABORT_SOFT_SUCCESS; ++i) {
                const Source child = child_source(p, pSource, i, pType[3], pType[2]);
                walk_message(p, pPlan, pWords, pType[2], 0, 0, offset + i * component, &child);
            }
            break;
        }
        case kOpTypeMatrix: {
            const uint32_t* pColumn = find_definition(p, pType[2]);
            const uint32_t columns = pType[3], rows = pColumn[3];
            const uint32_t component = (uint32_t)type_size(p, pColumn[2], 0, 0);
            const bool row_major = find_member_decoration(p, parent_struct, member, kDecorationRowMajor, 0) != 0;
            const uint32_t stride =
                find_member_decoration(p, parent_struct, member, kDecorationMatrixStride, (row_major ? columns : rows) * component);
            for (uint32_t c = 0; c < columns && p->error == SHADER_ABORT_SOFT_SUCCESS; ++c) {
                const Source column = child_source(p, pSource, c, columns, pType[2]);
                for (uint32_t r = 0; r < rows && p->error == SHADER_ABORT_SOFT_SUCCESS; ++r) {
                    const Source element = child_source(p, &column, r, rows, pColumn[2]);
                    const uint32_t at = row_major ? r * stride + c * component : c * stride + r * component;
                    walk_message(p, pPlan, pWords, pColumn[2], 0, 0, offset + at, &element);
                }
            }
            break;
        }
        case kOpTypeArray: {
            const uint32_t count = array_length(p, pType);
            const uint32_t stride =
                find_decoration(p, type, kDecorationArrayStride, (uint32_t)type_size(p, pType[2], parent_struct, member));
            for (uint32_t i = 0; i < count && p->error == SHADER_ABORT_SOFT_SUCCESS; ++i) {
                const Source child = child_source(p, pSource, i, count, pSrc[2]);
                walk_message(p, pPlan, pWords, pType[2], parent_struct, member, offset + i * stride, &child);
            }
            break;
        }
        case kOpTypeStruct:
            for (uint32_t i = 0; i + 2 < length_of(pType) && p->error == SHADER_ABORT_SOFT_SUCCESS; ++i) {
                const Source child = child_source(p, pSource, i, length_of(pType) - 2, pSrc[2 + i]);
                const uint32_t member_offset = find_member_decoration(p, type, i, kDecorationOffset, 0);
                walk_message(p, pPlan, pWords, pType[2 + i], type, i, offset + member_offset, &child);
            }
            break;
        default:
            p->error = SHADER_ABORT_SOFT_ERROR_UNSUPPORTED;
    }
}

// The Message as a Source. Only a struct or array Message can have a different type than the Message Type.
static Source message_source(Patcher* p, const uint32_t* pInst) {
    uint32_t type = pInst[1];
    const uint32_t type_opcode = definition_opcode(p, type);
    if (type_opcode == kOpTypeStruct || type_opcode == kOpTypeArray) {
        const uint32_t* pMessage = find_definition(p, pInst[2]);
        if (pMessage == NULL || result_id_word(opcode_of(pMessage)) != 2) {
            p->error = SHADER_ABORT_SOFT_ERROR_UNSUPPORTED;
        } else {
            type = pMessage[1];
        }
    }
    return value_source(p, pInst[2], type);
}

// Works out the constant words of every record, before the globals are written
static void plan_aborts(Patcher* p) {
    uint32_t a = 0;
    uint64_t total_words = 0;  // 64-bit: many aborts of one big message add up
    for (size_t offset = 5; offset < p->word_count && p->error == SHADER_ABORT_SOFT_SUCCESS;
         offset += length_of(p->pWords + offset)) {
        const uint32_t* pInst = p->pWords + offset;
        if (opcode_of(pInst) != kOpAbortKHR) {
            continue;
        }
        AbortPlan* pPlan = &p->pAborts[a++];  // its pType is from read_module()
        const uint32_t words = pPlan->pType->record_words;
        total_words += words;
        if (total_words > kMaxOutputWords) {
            p->error = SHADER_ABORT_SOFT_ERROR_UNSUPPORTED;  // the records alone wouldn't fit in the output
            return;
        }
        pPlan->pConstant = (uint32_t*)calloc(words * 2, sizeof(uint32_t));
        if (pPlan->pConstant == NULL) {
            p->error = SHADER_ABORT_SOFT_ERROR_OUT_OF_MEMORY;
            return;
        }
        pPlan->pIds = pPlan->pConstant + words;
        pPlan->pConstant[0] = pPlan->pType->payload_size;  // [1] is the high half, 0
        const Source source = message_source(p, pInst);
        walk_message(p, pPlan, NULL, pInst[1], 0, 0, 0, &source);
    }
    // Every emit_constant() fits with room to spare: the record words, the ones in emit_globals() and the array lengths
    const uint64_t needed = 2 * (total_words + 32 + 2 * (uint64_t)p->message_type_count);
    uint32_t slots = 64;
    while (slots < needed && slots < kMaxConstantSlots) slots *= 2;
    if (slots < needed && p->error == SHADER_ABORT_SOFT_SUCCESS) {
        p->error = SHADER_ABORT_SOFT_ERROR_UNSUPPORTED;
        return;
    }
    p->constant_mask = slots - 1;
    p->pConstants = (ConstantSlot*)calloc(slots, sizeof(ConstantSlot));
    if (p->pConstants == NULL && p->error == SHADER_ABORT_SOFT_SUCCESS) {
        p->error = SHADER_ABORT_SOFT_ERROR_OUT_OF_MEMORY;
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

// Replaces "OpAbortKHR %type %message" with
//
//     first = !flag; flag = true                  (only if callers need to know)
//     amount = requestedSize <= capacity && first ? record_size : 0
//     offset = atomicAdd(requestedSize, amount)
//     if (offset <= capacity - record_size && first) {
//         messages[offset] = uint[record_size / 4]{payload_size, 0, payload words...}
//         atomicMax(messageDataSize, offset + record_size)
//     }
//     return
//
// Adding 0 once the buffer is full stops requestedSize from wrapping around. It is <= and not <, so a buffer that is
// exactly full still takes one more reservation, and requestedSize > messageDataSize whenever a message was dropped.
// Only a message that fits is written, and they are reserved in order, so every byte up to messageDataSize is a whole
// message.
//
// Why it returns, and doesn't carry on after the abort like debugPrintf would: OpAbortKHR ends its block, and glslang
// and Slang both treat an abort as never returning, so the code after it is already gone from the module:
//   * glslang drops the rest of the scope. "if (x) { abortEXT(...); y = 1; }" has no "y = 1", and in a non-void
//     function "abortEXT(...); return 7;" has no "return 7" (so there is no value to return, hence the zero).
//   * Slang inlines a helper that always aborts and deletes everything after the call to it.
// (glslang 77380f9e, Slang 2026.13.1.) The furthest execution could go is the merge block of the innermost selection
// construct, the code after the "if", with an OpUndef for the new predecessor in the merge block's OpPhis. That covers
// "if (!ok) abort(...)", but not code a compiler already removed, and an optimizer is free to assume the condition holds
// after the "if" (not seen, but nothing stops it). Returning, and making the callers return too, is the only behavior
// that matches the shader as written. A tool that prints and keeps going should rewrite debugPrintfEXT
// (NonSemantic.DebugPrintf) instead, which compilers keep running after.
static void emit_abort(Patcher* p, const uint32_t* pInst, const Function* pFunction) {
    const AbortPlan* pPlan = &p->pAborts[p->abort_index++];
    const MessageType* pType = pPlan->pType;

    // An invocation that already aborted, and kept going in a loop's continue construct (see add_start_checks()), doesn't
    // report a second message
    uint32_t first = 0;
    if (p->need_flag) {
        const uint32_t aborted = new_id(p);
        first = new_id(p);
        emit3(p, kOpLoad, p->bool_type, aborted, p->flag_id);
        emit3(p, kOpLogicalNot, p->bool_type, first, aborted);
        emit2(p, kOpStore, p->flag_id, p->true_id);
    }
    const uint32_t requested_ptr = new_id(p), current = new_id(p), amount = new_id(p), offset = new_id(p);
    uint32_t has_room = new_id(p);
    emit3(p, kOpBitcast, p->uint_ptr_type, requested_ptr, p->requested_address_id);
    emit5(p, kOpAtomicLoad, p->uint_type, current, requested_ptr, p->scope_id, p->zero_id);
    emit4(p, kOpULessThanEqual, p->bool_type, has_room, current, p->capacity_id);
    if (first != 0) {
        const uint32_t both = new_id(p);
        emit4(p, kOpLogicalAnd, p->bool_type, both, has_room, first);
        has_room = both;
    }
    emit5(p, kOpSelect, p->uint_type, amount, has_room, pType->record_size_id, p->zero_id);
    emit6(p, kOpAtomicIAdd, p->uint_type, offset, requested_ptr, p->scope_id, p->zero_id, amount);
    if (!pType->fits) {
        emit_return(p, pFunction);  // counted in requestedSize, so the host knows a message was dropped
        return;
    }
    // offset <= capacity - record_size, and not offset + record_size <= capacity, which can wrap around when many
    // invocations read requestedSize before any of them adds to it
    const uint32_t fits = new_id(p), write_label = new_id(p), merge_label = new_id(p);
    uint32_t write = fits;
    emit4(p, kOpULessThanEqual, p->bool_type, fits, offset, pType->limit_id);
    if (first != 0) {
        write = new_id(p);
        emit4(p, kOpLogicalAnd, p->bool_type, write, fits, first);
    }
    emit2(p, kOpSelectionMerge, merge_label, 0);
    emit3(p, kOpBranchConditional, write, write_label, merge_label);

    emit1(p, kOpLabel, write_label);
    const uint32_t end = new_id(p);
    emit4(p, kOpIAdd, p->uint_type, end, offset, pType->record_size_id);
    // Each abort has its own plan, so the runtime words go straight into its pIds
    const Source source = message_source(p, pInst);
    walk_message(p, pPlan, pPlan->pIds, pInst[1], 0, 0, 0, &source);
    const uint32_t record = new_id(p);
    put(p, ((3 + pType->record_words) << 16) | kOpCompositeConstruct);
    put(p, pType->array_id);
    put(p, record);
    for (uint32_t i = 0; i < pType->record_words; ++i) {
        put(p, pPlan->pIds[i]);
    }
    const uint32_t record_ptr = emit_pointer(p, p->record_lo_id, p->record_hi_id, offset, pType->pointer_id);
    emit4(p, kOpStore, record_ptr, record, kMemoryAccessAligned, 8);
    const uint32_t written_ptr = new_id(p), unused = new_id(p);
    emit3(p, kOpBitcast, p->uint_ptr_type, written_ptr, p->written_address_id);
    emit6(p, kOpAtomicUMax, p->uint_type, unused, written_ptr, p->scope_id, p->zero_id, end);
    emit1(p, kOpBranch, merge_label);

    emit1(p, kOpLabel, merge_label);
    emit_return(p, pFunction);
}

// After a call to a function that may abort: "if (flag) return;". The rest of |block_label| goes in a new block.
static void emit_split(Patcher* p, const Function* pFunction, uint32_t block_label) {
    const uint32_t loaded = new_id(p), return_label = new_id(p), continue_label = new_id(p);
    p->pLabelMap[block_label] = continue_label;
    emit3(p, kOpLoad, p->bool_type, loaded, p->flag_id);
    emit2(p, kOpSelectionMerge, continue_label, 0);
    emit3(p, kOpBranchConditional, loaded, return_label, continue_label);
    emit1(p, kOpLabel, return_label);
    emit_return(p, pFunction);
    emit1(p, kOpLabel, continue_label);
    emit_block_start(p);
}

static void emit_loop_merge(Patcher* p, const uint32_t* pLoopMerge, uint32_t header) {
    for (uint32_t i = 0; i < length_of(pLoopMerge); ++i) {
        const bool new_continue = i == 2 && p->pNewContinue[header] != 0;  // word 2 is the Continue Target
        put(p, new_continue ? p->pNewContinue[header] : pLoopMerge[i]);
    }
}

// Word offset of the Decoration operand of a decorate instruction, 0 if |opcode| isn't one
static uint32_t decoration_operand(uint32_t opcode) {
    if (opcode == kOpDecorate || opcode == kOpDecorateId || opcode == kOpDecorateString) {
        return 2;
    }
    if (opcode == kOpMemberDecorate || opcode == kOpMemberDecorateString) {
        return 3;
    }
    return 0;
}

static void emit_module(Patcher* p) {
    for (size_t i = 0; i < 5; ++i) {
        put(p, p->pWords[i]);  // the bound (word 3) is fixed at the end
    }

    bool capabilities_done = false, extensions_done = false, globals_done = false;
    const Function* pFunction = NULL;
    size_t hoist_merge = 0;    // OpLoopMerge to move up, once the OpPhis of its header are written
    uint32_t hoist_label = 0;  // the block with the rest of the header
    bool start_check = false;  // the block has to check the flag, once its OpPhis are written (and it is hoisted)
    size_t terminator = 0;     // the last instruction of the block
    uint32_t block_label = 0;
    uint32_t block_splits = 0;

    for (size_t offset = 5; offset < p->word_count && p->error == SHADER_ABORT_SOFT_SUCCESS;
         offset += length_of(p->pWords + offset)) {
        const uint32_t* pInst = p->pWords + offset;
        const uint32_t opcode = opcode_of(pInst);
        const uint32_t length = length_of(pInst);

        // Nothing is added to a module with no OpAbortKHR, only the declarations are removed
        if (!capabilities_done && opcode != kOpCapability) {
            if (p->abort_count > 0 && !p->has_psb_capability) {
                emit1(p, kOpCapability, kCapabilityPhysicalStorageBufferAddresses);
            }
            capabilities_done = true;
        }
        if (!extensions_done && opcode != kOpCapability && opcode != kOpExtension) {
            // Core in 1.5. Also added when the capability is already there from SPV_EXT_physical_storage_buffer: before
            // 1.5, an OpBitcast from a uvec2 to a pointer needs the KHR extension.
            if (p->abort_count > 0 && !p->has_psb_extension && p->version < kSpirvVersion1_5) {
                emit_string_instruction(p, kOpExtension, "SPV_KHR_physical_storage_buffer");
            }
            extensions_done = true;
        }
        if (offset == p->types_begin) {
            for (uint32_t m = 0; m < p->message_type_count; ++m) {
                emit3(p, kOpDecorate, p->pMessageTypes[m].array_id, kDecorationArrayStride, 4);
            }
        }
        if (!globals_done && opcode == kOpFunction && p->abort_count > 0) {
            emit_globals(p);
            globals_done = true;
        }
        if ((hoist_label != 0 || start_check) && !stays_before_check(p, offset)) {
            if (hoist_label != 0) {
                emit_loop_merge(p, p->pWords + hoist_merge, block_label);
                emit1(p, kOpBranch, hoist_label);
                emit1(p, kOpLabel, hoist_label);
                emit_block_start(p);
                hoist_label = 0;
            }
            if (start_check) {
                emit_split(p, pFunction, block_label);
                start_check = false;
            }
        }

        const uint32_t decoration = decoration_operand(opcode);
        if (opcode == kOpCapability || opcode == kOpExtension) {
            if (!is_abort_declaration(pInst)) {
                copy_instruction(p, pInst);
            }
        } else if (opcode == kOpMemoryModel && p->abort_count > 0) {
            emit2(p, kOpMemoryModel, kAddressingModelPhysicalStorageBuffer64, pInst[2]);
        } else if (opcode == kOpEntryPoint && p->need_flag && p->version >= kSpirvVersion1_4) {
            // Starting with SPIR-V 1.4, every global variable an entry point uses is in its interface
            if (length == kMaxInstructionWords) {
                p->error = SHADER_ABORT_SOFT_ERROR_UNSUPPORTED;  // no room for one more
                break;
            }
            put(p, ((length + 1) << 16) | opcode);
            for (uint32_t i = 1; i < length; ++i) {
                put(p, pInst[i]);
            }
            put(p, p->flag_id);
        } else if (decoration != 0) {
            const bool utf = pInst[decoration] == kDecorationUTFEncodedKHR;
            // SpecId is only legal on a spec constant, and OpSpecConstantDataKHR becomes a plain constant
            const bool spec_id = opcode == kOpDecorate && pInst[decoration] == kDecorationSpecId &&
                                 definition_opcode(p, pInst[1]) == kOpSpecConstantDataKHR;
            if (!utf && !spec_id) {
                copy_instruction(p, pInst);
            }
        } else if (opcode == kOpConstantDataKHR || opcode == kOpSpecConstantDataKHR) {
            emit_constant_data(p, pInst);
        } else if (opcode == kOpFunction) {
            pFunction = find_function(p, offset);
            p->sampled_image_count = 0;
            copy_instruction(p, pInst);
        } else if (opcode == kOpLabel) {
            block_label = pInst[1];
            block_splits = 0;
            p->line = p->scope = p->debug_line = 0;
            p->sampled_image_count = 0;
            copy_instruction(p, pInst);
            if (p->need_flag) {
                const Block block = scan_block(p, offset);
                start_check = p->pStartCheck[block_label];
                // A return isn't allowed in a continue construct, so a call there doesn't split the block (see below)
                block_splits = (p->pContinue[block_label] == 0 ? block.call_count : 0) + start_check;
                terminator = block.terminator;
                if (block.loop_merge != 0 && block_splits > 0) {
                    // A loop header is cut down to its OpPhis, the OpLoopMerge and a branch to the rest of the block
                    hoist_merge = block.loop_merge;
                    hoist_label = new_id(p);
                    if (p->pWords[block.loop_merge + 2] == block_label) {
                        // A loop that is its own continue target (one block) isn't one block anymore, so it needs a new
                        // continue target too
                        p->pNewContinue[block_label] = new_id(p);
                        p->pBackEdge[block_label] = block_label;
                    }
                }
            }
        } else if (opcode == kOpLoopMerge && offset == hoist_merge) {
            // already written in the loop header
        } else if (opcode == kOpLoopMerge) {
            emit_loop_merge(p, pInst, block_label);
        } else if (opcode == kOpPhi && p->pNewContinue[block_label] != 0) {
            put(p, pInst[0]);  // an OpPhi of a loop header: the back edge comes from the new continue target
            for (uint32_t i = 1; i < length; ++i) {
                const bool back_edge = i >= 4 && i % 2 == 0 && p->pBackEdge[pInst[i]] == block_label;
                put(p, back_edge ? p->pNewContinue[block_label] : pInst[i]);
            }
        } else if (offset == terminator && p->pBackEdge[block_label] != 0) {
            // An OpBranch or OpBranchConditional back to the loop header now goes to the new continue target, which does
            const uint32_t header = p->pBackEdge[block_label];
            put(p, pInst[0]);
            for (uint32_t i = 1; i < length; ++i) {
                const bool label = opcode == kOpBranch || (opcode == kOpBranchConditional && (i == 2 || i == 3));
                put(p, label && pInst[i] == header ? p->pNewContinue[header] : pInst[i]);
            }
            emit1(p, kOpLabel, p->pNewContinue[header]);
            emit1(p, kOpBranch, header);
        } else if (calls_may_abort(p, pInst)) {
            copy_instruction_remapped(p, pInst);
            if (p->pContinue[block_label] == 0) {
                emit_split(p, pFunction, block_label);
            }
        } else if (opcode == kOpAbortKHR) {
            emit_abort(p, pInst, pFunction);
        } else {
            // Kept for the pieces of a split block, see emit_block_start()
            if (opcode == kOpLine) {
                p->line = offset;
            } else if (opcode == kOpNoLine) {
                p->line = 0;
            } else if (is_debug_info(p, pInst) && (pInst[4] == kDebugScope || pInst[4] == kDebugNoScope)) {
                p->scope = pInst[4] == kDebugScope ? offset : 0;
            } else if (is_debug_info(p, pInst) && (pInst[4] == kDebugLine || pInst[4] == kDebugNoLine)) {
                p->debug_line = pInst[4] == kDebugLine ? offset : 0;
            } else if (opcode == kOpSampledImage && block_splits > 0) {
                if (p->sampled_image_count == kMaxSampledImages) {
                    p->error = SHADER_ABORT_SOFT_ERROR_UNSUPPORTED;
                    break;
                }
                p->sampled_images[p->sampled_image_count][0] = pInst[2];
                p->sampled_images[p->sampled_image_count][1] = pInst[2];
                p->sampled_image_offsets[p->sampled_image_count++] = offset;
            }
            copy_instruction_remapped(p, pInst);
        }
    }

    if (p->next_id > kMaxIdBound && p->error == SHADER_ABORT_SOFT_SUCCESS) {
        p->error = SHADER_ABORT_SOFT_ERROR_UNSUPPORTED;
    }
    if (p->pOut == NULL || p->out_count > p->out_capacity || p->error != SHADER_ABORT_SOFT_SUCCESS) {
        return;
    }
    p->pOut[3] = p->next_id;
    // A block that was split is no longer the predecessor in an OpPhi, the last of its pieces is. The OpPhi can come
    // before the block, so this is done once everything is written.
    for (size_t offset = 5; p->need_flag && offset < p->out_count; offset += length_of(p->pOut + offset)) {
        uint32_t* pInst = p->pOut + offset;
        for (uint32_t i = 4; opcode_of(pInst) == kOpPhi && i < length_of(pInst); i += 2) {
            // A new continue target's label is past the input's bound
            if (pInst[i] < p->bound && p->pLabelMap[pInst[i]] != 0) pInst[i] = p->pLabelMap[pInst[i]];
        }
    }
}

ShaderAbortSoftResult shader_abort_soft_patch(const uint32_t* pCode, size_t codeSize, VkDeviceAddress bufferAddress,
                                              VkDeviceSize bufferSize, uint32_t* pOutCode, size_t* pOutCodeSize) {
    // The size doesn't depend on the address, so a size query can pass 0 before the buffer exists
    if ((bufferAddress == 0 && pOutCode != NULL) || bufferAddress % 8 != 0 || bufferSize < 16 || bufferSize > (1u << 30)) {
        return SHADER_ABORT_SOFT_ERROR_BAD_BUFFER;
    }

    Patcher patcher;
    memset(&patcher, 0, sizeof(patcher));
    Patcher* p = &patcher;
    p->pWords = pCode;
    p->word_count = codeSize / 4;
    p->version = pCode[1];
    p->bound = pCode[3];
    p->address = bufferAddress;
    p->capacity = (uint32_t)((bufferSize - SHADER_ABORT_SOFT_HEADER_SIZE) & ~(uint64_t)7);
    p->pOut = pOutCode;
    p->out_capacity = pOutCode != NULL ? *pOutCodeSize / 4 : 0;

    p->next_id = p->bound;

    ShaderAbortSoftResult result = read_module(p);
    if (result == SHADER_ABORT_SOFT_SUCCESS && p->abort_count == 0 && !p->declares_abort) {
        // Nothing to do, so a plain copy
        if (pOutCode != NULL && *pOutCodeSize >= codeSize) {
            memcpy(pOutCode, pCode, codeSize);
        } else if (pOutCode != NULL) {
            result = SHADER_ABORT_SOFT_ERROR_OUTPUT_SIZE;
        }
        p->out_count = p->word_count;
    } else if (result == SHADER_ABORT_SOFT_SUCCESS) {
        if (p->need_flag) {
            p->flag_id = new_id(p);  // the OpEntryPoint needs it, before the globals are written
        }
        for (uint32_t m = 0; m < p->message_type_count; ++m) {
            p->pMessageTypes[m].array_id = new_id(p);  // decorated before the globals are written
        }
        plan_aborts(p);
        if (p->error == SHADER_ABORT_SOFT_SUCCESS) {
            emit_module(p);
        }
        result = p->error;
        if (result == SHADER_ABORT_SOFT_SUCCESS && p->out_count > kMaxOutputWords) {
            result = SHADER_ABORT_SOFT_ERROR_UNSUPPORTED;
        }
        if (result == SHADER_ABORT_SOFT_SUCCESS && pOutCode != NULL && p->out_count > p->out_capacity) {
            result = SHADER_ABORT_SOFT_ERROR_OUTPUT_SIZE;
        }
    }

    if (result == SHADER_ABORT_SOFT_SUCCESS) {
        *pOutCodeSize = p->out_count * 4;
    }
    free(p->pDefs);
    free(p->pMayAbort);
    free(p->pLabelMap);
    free(p->pContinue);
    free(p->pStartCheck);
    free(p->pNewContinue);
    free(p->pBackEdge);
    free(p->pStructSizes);
    free(p->pFunctions);
    free(p->pMessageTypes);
    for (uint32_t a = 0; p->pAborts != NULL && a < p->abort_count; ++a) {
        free(p->pAborts[a].pConstant);
    }
    free(p->pAborts);
    free(p->pConstants);
    return result;
}

bool shader_abort_soft_read_messages(const void* pBuffer, VkDeviceSize bufferSize, ShaderAbortMessageCallback pCallback,
                                     void* pUserData) {
    ShaderAbortSoftHeader header;
    memcpy(&header, pBuffer, sizeof(header));
    const uint64_t capacity = (bufferSize - SHADER_ABORT_SOFT_HEADER_SIZE) & ~(uint64_t)7;
    const uint64_t size = header.messageDataSize <= capacity ? header.messageDataSize : capacity;  // never trust the GPU
    shader_abort_for_each_message((const uint8_t*)pBuffer + SHADER_ABORT_SOFT_HEADER_SIZE, size, pCallback, pUserData);
    return header.requestedSize <= size;
}

void shader_abort_soft_reset(void* pBuffer) { memset(pBuffer, 0, SHADER_ABORT_SOFT_HEADER_SIZE); }
