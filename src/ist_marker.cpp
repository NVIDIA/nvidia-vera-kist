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
#include <ist_marker.hpp>
#include <phosphor-logging/lg2.hpp>

#include <fstream>
#include <system_error>

namespace fs = std::filesystem;

static bool write_marker(const fs::path& file, const char* state)
{
    std::ofstream out(file, std::ios::trunc);
    out << state << '\n';
    out.close();
    if (!out)
    {
        lg2::error("IST: failed to write marker {PATH}", "PATH", file.string());
        return false;
    }
    return true;
}

bool ist_marker_assert(const fs::path& dir, const std::string& name)
{
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec)
    {
        lg2::error("IST: failed to create {DIR}: {ERROR}", "DIR", dir.string(),
                   "ERROR", ec.message());
        return false;
    }
    return write_marker(dir / name, "asserted");
}

bool ist_marker_deassert(
    const fs::path& dir, const std::string& name,
    const std::function<std::optional<bool>()>& in_progress)
{
    const fs::path file = dir / name;
    std::error_code ec;
    if (!fs::exists(file, ec))
    {
        return true;
    }
    if (in_progress() == false)
    {
        fs::remove(file, ec);
        if (ec)
        {
            lg2::error("IST: failed to remove marker {PATH}: {ERROR}", "PATH",
                       file.string(), "ERROR", ec.message());
            return false;
        }
        return true;
    }
    return write_marker(file, "deasserted");
}
