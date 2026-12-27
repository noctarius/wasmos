///
/// @file BinaryModule.hpp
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
#ifndef BINARY_MODULE_HPP
#define BINARY_MODULE_HPP

#include "src/config.hpp"
#include "src/core/common/Span.hpp"
#include "src/core/common/util.hpp"

namespace vb {

///
/// @brief Parse the Binary Module which is emitted by compiler
/// @note this class only stores pointer of BinaryModule sections, it doesn't hold the storage
///
class BinaryModule final {
public:
  /// @brief Type of the pointer to the trap implementation
  using TrapFncPtr = void (*)(uint8_t *linearMemoryBase, uint32_t trapCode);

  /// @brief Current version of the binary module: upstream version 3 in the low half; the high half is the WASMOS
  /// revision (1: page-aligned basedata and mutable imported globals in the globals section; 2: the canonical signature
  /// map of an imported table and the body offset of every exported function; 3: the memory-size record of a link-set
  /// member; 4: the link-set binding section, the link-set member flag and the segment bases; 5: the start function's
  /// body offset; 6: the basedata field Basedata::FromEnd::shadowStackLow), so a binary compiled before a revision is
  /// refused rather than run with another layout
  static constexpr uint32_t versionNumber{(6U << 16U) | 3U};

  /// @brief Default constructor
  BinaryModule() VB_NOEXCEPT = default;

  ///
  /// @brief Parse a Binary Module
  ///
  /// @param module binary module bytes
  /// @throw vb::RuntimeError start address of the binary module in unaligned
  /// @throw vb::RuntimeError binary module version mismatch
  ///
  void init(Span<uint8_t const> const &module);

  ///@see startAddress_
  ///@return Non nullptr
  inline uint8_t const *getStartAddress() const VB_NOEXCEPT {
    return startAddress_;
  }

  ///@see endAddress_
  ///@return Non nullptr
  inline uint8_t const *getEndAddress() const VB_NOEXCEPT {
    return endAddress_;
  }

  ///@brief convert offset to start to offset to end
  ///@param offsetToStart offset to start
  ///@return offset to end
  inline uint32_t offsetToEnd(uint32_t const offsetToStart) const VB_NOEXCEPT {
    return static_cast<uint32_t>(pSubAddr(endAddress_, startAddress_)) - offsetToStart;
  }

  ///@see moduleBinaryLength_
  inline uint32_t getModuleBinaryLength() const VB_NOEXCEPT {
    return moduleBinaryLength_;
  }
  ///@see stacktraceEntryCount_
  inline uint32_t getStacktraceEntryCount() const VB_NOEXCEPT {
    return stacktraceEntryCount_;
  }

  ///@brief get address of landing pad in passive mode or memory extend function in active mode
  ///@return Non nullptr if job has linear memory
  ///@return nullptr if job doesn't have linear memory
  inline uint8_t const *getLandingPadOrMemoryExtendFncAddress() const VB_NOEXCEPT {
    return landingPadAddress_;
  }
  ///@see linkDataLength_
  inline uint32_t getLinkDataLength() const VB_NOEXCEPT {
    return linkDataLength_;
  }

  /// @brief Link-data offset of the canonical signature map of a module calling through a link set's table,
  /// UINT32_MAX for any other
  inline uint32_t getSigMapLinkDataOffset() const VB_NOEXCEPT {
    return sigMapLinkDataOffset_;
  }
  /// @brief Number of u32 entries (the module's type count) of the canonical signature map, 0 without one
  inline uint32_t getSigMapCount() const VB_NOEXCEPT {
    return sigMapCount_;
  }
  /// @brief Link-data offset of the memory-size record (LinkSetMemory) of a link-set member with a memory, UINT32_MAX
  /// for any other
  inline uint32_t getMemCellLinkDataOffset() const VB_NOEXCEPT {
    return memCellLinkDataOffset_;
  }
  /// @brief The most wasm pages memory.grow reaches by the module's own declaration (65536 without a maximum)
  inline uint32_t getDeclaredMaxMemoryPages() const VB_NOEXCEPT {
    return declaredMaxMemoryPages_;
  }
  /// @brief Link-data offset of the bound global (__memory_base) every data segment is relative to, UINT32_MAX for
  /// absolute segments
  inline uint32_t getDataBaseLinkDataOffset() const VB_NOEXCEPT {
    return dataBaseLinkDataOffset_;
  }
  /// @brief Link-data offset of the bound global (__table_base) every element segment is relative to, UINT32_MAX for
  /// absolute segments
  inline uint32_t getElementBaseLinkDataOffset() const VB_NOEXCEPT {
    return elementBaseLinkDataOffset_;
  }
  /// @brief Whether the binary was compiled as a member of a dylink.0 link set (Compiler::isLinkSetMember)
  inline bool isLinkSetMember() const VB_NOEXCEPT {
    return linkSetMember_;
  }
  /// @brief The CPU features (CpuFeature bits) the binary's code executes instructions of, a subset of those it was
  /// compiled for (Compiler::setCpuFeatures); 0 for baseline code. A CPU lacking any of them cannot run the binary.
  inline uint32_t getRequiredCpuFeatures() const VB_NOEXCEPT {
    return requiredCpuFeatures_;
  }
  /// @brief End address of the link-set binding section (OPBVLB8 excluded)
  inline uint8_t const *getLinkSetBindingSectionEnd() const VB_NOEXCEPT {
    return linkSetBindingSectionEnd_;
  }

  ///@see tableStart_
  ///@return Non nullptr
  inline uint8_t const *getTableStart() const VB_NOEXCEPT {
    return tableStart_;
  }

  ///@see linkStatusStart_
  ///@return Non nullptr
  inline uint8_t const *getLinkStatusStart() const VB_NOEXCEPT {
    return linkStatusStart_;
  }

  ///@see
  ///@return Non nullptr
  inline uint8_t const *getExportedFunctionsEnd() const VB_NOEXCEPT {
    return exportedFunctionsEnd_;
  }

  ///@see exportedGlobalsEnd_
  ///@return Non nullptr
  inline uint8_t const *getExportedGlobalsSectionEnd() const VB_NOEXCEPT {
    return exportedGlobalsEnd_;
  }
  ///@see initialMemorySize_
  inline uint32_t getInitialMemorySize() const VB_NOEXCEPT {
    return initialMemorySize_;
  }
  ///
  /// @brief If current module has linear memory
  ///
  /// @return true
  /// @return false
  ///
  inline bool hasLinearMemory() const VB_NOEXCEPT {
    return initialMemorySize_ != 0xFF'FF'FF'FFU;
  }

  ///@see dynamicallyImportedFunctionsSectionEnd_
  ///@return Non nullptr
  inline uint8_t const *getDynamicallyImportedFunctionsSectionEnd() const VB_NOEXCEPT {
    return dynamicallyImportedFunctionsSectionEnd_;
  }
  ///@see mutableGlobalsSectionEnd_
  ///@return Non nullptr
  inline uint8_t const *getMutableGlobalsSectionEnd() const VB_NOEXCEPT {
    return mutableGlobalsSectionEnd_;
  }

  ///@see startFunctionBinaryOffset_
  inline uint32_t getStartFunctionBinaryOffset() const VB_NOEXCEPT {
    return startFunctionBinaryOffset_;
  }
  ///@see startFunctionBodyOffset_
  inline uint32_t getStartFunctionBodyOffset() const VB_NOEXCEPT {
    return startFunctionBodyOffset_;
  }
  ///@see functionNameSectionEnd_
  ///@return Non nullptr
  inline uint8_t const *getFunctionNameSectionEnd() const VB_NOEXCEPT {
    return functionNameSectionEnd_;
  }
  ///@see numDataSegments_
  inline uint32_t getNumDataSegments() const VB_NOEXCEPT {
    return numDataSegments_;
  }
  ///@see dataSegmentsEnd_
  ///@return Non nullptr
  inline uint8_t const *getDataSegmentsEnd() const VB_NOEXCEPT {
    return dataSegmentsEnd_;
  }

  ///
  /// @brief If the the Binary Module is debug build or release build
  ///
  /// @return true debug build
  /// @return false release build
  ///
  inline bool debugMode() const VB_NOEXCEPT {
    return debugMode_;
  }

  ///
  /// @brief Get the pointer to the trap implementation
  /// First argument passed to this argument must be the current base of the linear memory, second argument should be
  /// the TrapCode
  ///
  /// @return Pointer to the trap implementation (Takes pointer to linear memory base as first parameter and trapCode as
  /// second parameter)
  inline TrapFncPtr getTrapFnc() const VB_NOEXCEPT {
    uint8_t *const trapFncAddress{pRemoveConst(getStartAddress())};
    return pCast<TrapFncPtr>(trapFncAddress);
  }

  /// @brief get the start address of table entry functions(the C++ to Wasm wrapper function) pointer array
  inline uint8_t const *getTableEntryFunctionsStart() const VB_NOEXCEPT {
    return tableEntryFunctionsStart_;
  }

  /// @brief get the size of Wasm table
  inline uint32_t getTableSize() const VB_NOEXCEPT {
    return tableSize_;
  }

private:
  uint8_t const *startAddress_;                           ///< Start address of the Binary Module
  uint8_t const *endAddress_;                             ///< End address of the Binary Module
  uint8_t const *landingPadAddress_;                      ///< Start address of landing pad
  uint8_t const *tableEntryFunctionsStart_;               ///< Start address of table entry functions section exclude the size field
  uint8_t const *tableStart_;                             ///< Start address of Table
  uint32_t sigMapLinkDataOffset_;                         ///< Link-data offset of the canonical signature map (OPBVMET5)
  uint32_t sigMapCount_;                                  ///< Entries of the canonical signature map (OPBVMET4)
  uint32_t memCellLinkDataOffset_;                        ///< Link-data offset of the memory-size record (OPBVMET6)
  uint32_t declaredMaxMemoryPages_;                       ///< Declared maximum memory size in wasm pages (OPBVMET7)
  uint32_t dataBaseLinkDataOffset_;                       ///< Link-data offset of the data segments' base (OPBVMET8)
  uint32_t elementBaseLinkDataOffset_;                    ///< Link-data offset of the element segments' base (OPBVMET9)
  bool linkSetMember_;                                    ///< Compiled as a link-set member (OPBVMET10)
  uint32_t requiredCpuFeatures_;                          ///< CPU features the code requires (OPBVMET10)
  uint8_t const *linkSetBindingSectionEnd_;               ///< End address of the link-set binding section
  uint8_t const *linkStatusStart_;                        ///< Start address of Link Status of Imported Functions
  uint8_t const *exportedFunctionsEnd_;                   ///< End address of exported functions section exclude the size field
  uint8_t const *exportedGlobalsEnd_;                     ///< End address of exported globals section exclude the size field
  uint8_t const *dynamicallyImportedFunctionsSectionEnd_; ///< End address of dynamic imported functions section exclude
                                                          ///< the size field
  uint8_t const *mutableGlobalsSectionEnd_;               ///< End address of mutable globals section exclude the size field
  uint8_t const *functionNameSectionEnd_;                 ///< End address of function names section exclude the size field
  uint8_t const *dataSegmentsEnd_;                        ///< End address of function names section exclude the Number of data segments field
  uint32_t initialMemorySize_;                            ///< inital memory size
  uint32_t startFunctionBinaryOffset_;                    ///< offset of start function end to binary module end
  uint32_t startFunctionBodyOffset_;                      ///< start function body offset from binary start (OPBVSF7), UINT32_MAX for none
  uint32_t numDataSegments_;                              ///< Number of data segments
  uint32_t linkDataLength_;                               ///< Sum of byte-widths of variables kept in the link data.
  uint32_t moduleBinaryLength_;                           ///< Length of the binary module exclude the size of length field itself
  uint32_t stacktraceEntryCount_;                         ///< Stacktrace record count
  uint32_t tableSize_;                                    ///< size of Wasm table
  bool debugMode_;                                        ///< If the the Binary Module is debug build or release build
};

} // namespace vb

#endif
