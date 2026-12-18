/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.
 * All rights reserved. SPDX-License-Identifier: Apache-2.0
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#pragma once

#include <filesystem>
#include <functional>
#include <optional>
#include <string>

/**
 * IST error markers: one file per marker in err_marker_dir. A marker holds
 * "asserted" while its condition is active and "deasserted" once it cleared
 * during an IST run, so the run still reports it (ist_app.cpp reads them).
 * Same contract as hooks/ist_marker.sh.
 */

inline constexpr char err_marker_dir[] = "/tmp/ist/err_marker";

/** @brief Write "asserted" to the marker; false if it could not be written. */
bool ist_marker_assert(const std::filesystem::path& dir,
                       const std::string& name);

/**
 * @brief The condition cleared.
 *
 * No marker: nothing to do, and in_progress is not called. IST known idle
 * (in_progress() == false): the marker is removed. IST running or state
 * unknown: it is kept as "deasserted" for the run to report and clean up.
 */
bool ist_marker_deassert(
    const std::filesystem::path& dir, const std::string& name,
    const std::function<std::optional<bool>()>& in_progress);
