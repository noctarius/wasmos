///
/// @file basedataoffsets.hpp
/// @copyright Copyright (C) 2025 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
/// SPDX-License-Identifier: Apache-2.0
/// Licensed under the Apache License, Version 2.0 (the "License");
/// you may not use this file except in compliance with the License.
/// You may obtain a copy of the License at
///
///     http://www.apache.org/licenses/LICENSE-2.0
///
/// Unless required by applicable law or agreed to in writing, software
/// distributed under the License is distributed on an "AS IS" BASIS,
/// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
/// See the License for the specific language governing permissions and
/// limitations under the License.
///
#ifndef BASEDATAOFFSETS_HPP
#define BASEDATAOFFSETS_HPP

#include <cstdint>

#include "src/config.hpp"
#include "src/core/common/util.hpp"

namespace Basedata {

namespace FromEnd {
#if INTERRUPTION_REQUEST
///
/// @brief How many bytes before the start of the linear memory the status flags are stored
///
constexpr int32_t statusFlags{8};
/// @brief Continuation 0
constexpr int32_t cont0{statusFlags};
#else
/// @brief Continuation 0
constexpr int32_t cont0 = 0;
#endif

#ifdef JIT_TARGET_TRICORE
#if TC_LINK_AUX_FNCS_DYNAMICALLY
///
/// @brief Pointer to an array of auxiliary host calls on TriCore. Only used if aux functions are to be linked
/// dynamically
///
constexpr int32_t arrDynSimpleFncCallsPtr{cont0 + 4};
///
/// @brief How many bytes before the start of the linear memory the PCX register for unwinding in case of a trap is
/// stored, use 8 instead of 4 (only 4 are needed) so everything is 8B aligned again
///
constexpr int32_t unwindPCXI{arrDynSimpleFncCallsPtr + 4};
#else
///
/// @brief How many bytes before the start of the linear memory the PCX register for unwinding in case of a trap is
/// stored, use 8 instead of 4 (only 4 are needed) so everything is 8B aligned again
///
constexpr int32_t unwindPCXI{cont0 + 8};
#endif

///
/// @brief How many bytes before the start of the linear memory the Wasm size in pages is stored
///
constexpr int32_t linMemWasmSize{unwindPCXI + 4};
#else
///
/// @brief How many bytes before the start of the linear memory the Wasm size in pages is stored
///
constexpr int32_t linMemWasmSize{cont0 + 4};
#endif
///
/// @brief How many bytes before the start of the linear memory the actual
///
constexpr int32_t actualLinMemByteSize{linMemWasmSize + 4};

#if (MAX_WASM_STACKSIZE_BEFORE_NATIVE_CALL != 0 && !ACTIVE_STACK_OVERFLOW_CHECK) ||                                                                  \
    (STACKSIZE_LEFT_BEFORE_NATIVE_CALL != 0 && ACTIVE_STACK_OVERFLOW_CHECK)
///
/// @brief How many bytes before the start of the linear memory the native stack fence is stored
///
constexpr int32_t nativeStackFence{actualLinMemByteSize + 8};
/// @brief Continuation 1
constexpr int32_t cont1{nativeStackFence};
#else
/// @brief Continuation 1
constexpr int32_t cont1 = actualLinMemByteSize;
#endif

#ifdef JIT_TARGET_TRICORE
/// @brief How many bytes before the start of the linear memory the jump target for traps is stored
constexpr int32_t trapHandlerPtr{cont1 + 4};
/// @brief How many bytes before the start of the linear memory the stack unwind target for traps is stored
constexpr int32_t trapStackReentry{trapHandlerPtr + 4};
#else
/// @brief How many bytes before the start of the linear memory the jump target for traps is stored
constexpr int32_t trapHandlerPtr{cont1 + 8};
/// @brief How many bytes before the start of the linear memory the stack unwind target for traps is stored
constexpr int32_t trapStackReentry{trapHandlerPtr + 8};
#endif

#if BUILTIN_FUNCTIONS
///
/// @brief How many bytes before the start of the linear memory the length of the linked memory is stored
///
constexpr int32_t linkedMemLen{trapStackReentry + 8};
///
/// @brief How many bytes before the start of the linear memory the pointer to the linked memory is stored
///
constexpr int32_t linkedMemPtr{linkedMemLen + 8};

/// @brief How many bytes before the start of the linear memory the pointer to the trace buffer is stored
constexpr int32_t traceBufferPtr{linkedMemPtr + 8};

/// @brief Continuation 2
constexpr int32_t cont2{traceBufferPtr};
#else
/// @brief Continuation 2
constexpr int32_t cont2 = trapStackReentry;
#endif

///
/// @brief How many bytes before the start of the linear memory a pointer to the Runtime is stored
///
constexpr int32_t runtimePtrOffset{cont2 + 8};

constexpr int32_t customCtxOffset{runtimePtrOffset + 8}; ///< Offset of the custom context pointer from the start of the job memory

///
/// @brief Size of a region in the basedata region that is reserved for spilling some registers
///
#ifdef JIT_TARGET_X86_64
constexpr int32_t spillSize{8};
#elif defined JIT_TARGET_AARCH64
constexpr int32_t spillSize{16};
#else
constexpr int32_t spillSize{0};
#endif

/// @brief How many bytes before the start of the linear memory a region of size spillSize begins where temporary data
/// can be stored
constexpr int32_t spillRegion{customCtxOffset + spillSize};

///
/// @brief How many bytes before the start of the linear memory a pointer to the Runtime is stored
///
constexpr int32_t jobMemoryDataPtrPtr{spillRegion + 8};
///
/// @brief How many bytes before the start of the linear memory a pointer to the memoryHelperPtr function (either memory
/// growth notifier or extension request helper) is stored
///
constexpr int32_t memoryHelperPtr{jobMemoryDataPtrPtr + 8};

#if ACTIVE_STACK_OVERFLOW_CHECK
///
/// @brief How many bytes before the start of the linear memory the stack fence for active stack overflow protection is
/// stored
///
constexpr int32_t stackFence{memoryHelperPtr + 8};
/// @brief Continuation 3
constexpr int32_t cont3{stackFence};
#else
/// @brief Continuation 3
constexpr int32_t cont3{memoryHelperPtr};
#endif

#if !LINEAR_MEMORY_BOUNDS_CHECKS
/// @brief Address where the landing pad should return to
constexpr int32_t landingPadRet{cont3 + 8};
/// @brief Target of the landing pad indirection
constexpr int32_t landingPadTarget{landingPadRet + 8};
/// @brief Continuation 4
constexpr int32_t cont4{landingPadTarget};
#else
constexpr int32_t cont4{cont3};
#endif

constexpr int32_t tableAddressOffset{cont4 + 8}; ///< store the address of wasm table

constexpr int32_t binaryModuleStartAddressOffset{tableAddressOffset + 8}; ///< store the address of binary module start

constexpr int32_t linkStatusAddressOffset{binaryModuleStartAddressOffset + 8}; ///< store the address of linked status

///
/// @brief How many bytes before the start of the linear memory the u32 lower bound of a link-set member's shadow-stack
/// pointer is stored (WASMOS docs/architecture/32-coroutines-futures-promises.md, §52.3): a global.set of the member's
/// imported env.__stack_pointer, or of the defined global it exports as __stack_pointer, to a value below it traps with
/// TrapCode::SHADOW_STACK_OVERFLOW; 0 is no bound. The embedder writes it; the runtime clears it at instantiation
///
constexpr int32_t shadowStackLow{linkStatusAddressOffset + 8};

/// @brief Pointer to the last frame for stacktrace collection
constexpr int32_t lastFrameRefPtr{shadowStackLow + 8};

//*************************************End of location definitions*************************************************** */

static_assert((lastFrameRefPtr % 8) == 0, "Main portion of base data not 8B aligned");

/// @brief How many bytes before the start of the linear memory the base of the stacktrace array is located
constexpr int32_t getStacktraceArrayBase(uint32_t const stacktraceRecordCount) VB_NOEXCEPT {
  uint32_t const rawArrSize{static_cast<uint32_t>(stacktraceRecordCount) * static_cast<uint32_t>(sizeof(uint32_t))};
  uint32_t const paddedArrSize{vb::roundUpToPow2(rawArrSize, 3U)};
  return lastFrameRefPtr + static_cast<int32_t>(paddedArrSize);
}

/// @brief Last continuation
constexpr int32_t getLast(uint32_t const stacktraceRecordCount) VB_NOEXCEPT {
  if (stacktraceRecordCount > 0U) {
    return getStacktraceArrayBase(stacktraceRecordCount);
  } else {
    return lastFrameRefPtr;
  }
}
} // namespace FromEnd

namespace FromStart {
///
/// @brief Offset of the base of the link data (where global variables and pointers to imported variables and functions
/// are stored) from the start of the job memory
///
constexpr uint32_t linkData{8U};
} // namespace FromStart

///
/// @brief Calculate the length of the basedata for a link data length
///
/// @param linkDataLength Length of the link data
/// @param stacktraceRecordCount Number of stack trace entries to record
/// @return uint32_t Length of the basedata, a multiple of 4 KiB
///
/// The length is padded (between the link data and the FromEnd fields) to a 4 KiB page, so linear memory starts
/// page-aligned in a page-aligned job memory: the instances of a dylink.0 link set map one linear memory into a window
/// each, and a page can only be mapped at one offset within a page (WASMOS docs/architecture/41-dynamic-libraries.md).
constexpr uint32_t length(uint32_t const linkDataLength, uint32_t const stacktraceRecordCount) VB_NOEXCEPT {
  return ((FromStart::linkData + linkDataLength) + static_cast<uint32_t>(FromEnd::getLast(stacktraceRecordCount)) + 4095U) & ~4095U;
}

} // namespace Basedata

///
/// @brief The funcref table shared by the instances of a dylink.0 link set (WASMOS
/// docs/architecture/41-dynamic-libraries.md, "WARP: One Instance per Module"). The embedder owns it and stores its
/// address (entry 0) in every instance's Basedata::FromEnd::tableAddressOffset; a link-set member with a table
/// (ModuleInfo::usesLinkSetTable) reads it in call_indirect. An entry whose code is 0 is empty and traps as not linked.
///
namespace LinkSetTable {
constexpr int32_t entryCount{-8};   ///< u32 number of entries, 8 bytes before entry 0
constexpr uint32_t entrySizeLog2{5U}; ///< 32-byte entries
constexpr uint32_t code{0U};        ///< u64 address of the function body (internal calling convention)
constexpr uint32_t linMem{8U};      ///< u64 linear-memory base of the instance the body belongs to
constexpr uint32_t jobMem{16U};     ///< u64 job-memory base of that instance
constexpr uint32_t sigId{24U};      ///< u32 the link set's canonical id of the function's signature

///
/// @brief The instance-switch save area of a call frame of such a module: call_indirect keeps the caller's instance
/// and the callee instance's previous trap-unwind target and stacktrace frame chain here while the callee runs
///
constexpr uint32_t switchArea{40U};
constexpr uint32_t saveLinMem{0U};       ///< the caller's linear-memory base
constexpr uint32_t saveJobMem{8U};       ///< the caller's job-memory base
constexpr uint32_t saveTrapReentry{16U}; ///< the callee's previous Basedata::FromEnd::trapStackReentry
constexpr uint32_t saveTrapHandler{24U}; ///< the callee's previous Basedata::FromEnd::trapHandlerPtr
constexpr uint32_t saveFrameRef{32U};    ///< the callee's previous Basedata::FromEnd::lastFrameRefPtr (stacktraces)
} // namespace LinkSetTable

///
/// @brief The memory-size binding of a dylink.0 link-set member with a memory (WASMOS
/// docs/architecture/41-dynamic-libraries.md, "WARP: One Instance per Module"): a link-data record that memory.size and
/// memory.grow go through, so every instance of a link set reads and grows one size. The embedder points sizeCell at
/// one u32 page count for the whole link set (Runtime::bindLinkSetMemory); 0 means the instance's own
/// Basedata::FromEnd::linMemWasmSize. memory.grow fails past maxPages.
///
namespace LinkSetMemory {
constexpr uint32_t sizeCell{0U};  ///< u64 address of the u32 memory size in wasm pages; 0 for the instance's own
constexpr uint32_t maxPages{8U};  ///< u32 most wasm pages memory.grow reaches
constexpr uint32_t length{16U};   ///< link-data bytes of the record
} // namespace LinkSetMemory

///
/// @brief What an entry of a link-set member's binding section binds at instantiation (WASMOS
/// docs/architecture/41-dynamic-libraries.md, "WARP: One Instance per Module"; Runtime::bindLinkSetValues): the values
/// a member's code reads from link data instead of having them folded in, so one compiled binary serves every load
/// address.
///
enum class LinkSetBinding : uint8_t {
  IMPORTED_GLOBAL = 0U, ///< the embedder's GlobalSymbol of the import's names into the global's link-data slot
  MEMORY_PAGES = 1U,    ///< the embedder's i32 GlobalSymbol named like the memory import: the instance's own initial size
  COPY = 2U             ///< a module global initialised from a bound import: the import's slot copied into its own
};

#endif
