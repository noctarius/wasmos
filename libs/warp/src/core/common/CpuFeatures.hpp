///
/// @file CpuFeatures.hpp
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
#ifndef CPUFEATURES_HPP
#define CPUFEATURES_HPP

#include <cstdint>

namespace vb {

///
/// @brief Optional CPU features a backend may generate code for, as a bit set
///
/// The caller passes the features the executing CPU implements per compilation (Compiler::setCpuFeatures); the
/// binary records the subset its code requires (BinaryModule::getRequiredCpuFeatures), so a loader can refuse a
/// binary the running CPU cannot execute. A backend ignores a feature of another architecture. 0 is the baseline
/// every supported CPU of the architecture executes.
///
namespace CpuFeature {
/// @brief aarch64 FEAT_LSE (ARMv8.1 Large System Extensions): the CAS and LD<op>/SWP atomic instructions, which the
/// aarch64 backend emits for the atomic read-modify-write opcodes instead of LDAXR/STLXR loops
constexpr uint32_t AARCH64_LSE{1U};
/// @brief Every feature this WARP version knows
constexpr uint32_t ALL{AARCH64_LSE};
} // namespace CpuFeature

} // namespace vb

#endif
