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
/**
 * ist-marker: set or clear an IST error marker for a hardware condition.
 *
 *   ist-marker create <NAME>   the condition is asserted
 *   ist-marker remove <NAME>   the condition cleared
 *
 * Started by the ist-marker-assert@<NAME> and ist-marker-deassert@<NAME>
 * units, which the platform's GPIO monitor runs on the edges of the line.
 * Does not need the IST service: a marker written before it starts is read
 * by the next run. On remove the IST state decides: idle -> the marker is
 * removed; running or unknown (service down) -> kept as "deasserted".
 */
#include <ist_marker.hpp>
#include <phosphor-logging/lg2.hpp>
#include <sdbusplus/bus.hpp>
#include <sdbusplus/exception.hpp>

#include <chrono>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

namespace
{

constexpr auto ist_service = "com.nvidia.vera.ist";
constexpr auto ist_path = "/com/nvidia/vera/ist";
constexpr auto ist_state_iface = "com.nvidia.vera.ist.State";
constexpr auto dbus_timeout = std::chrono::seconds(3);

/** @brief IstInProgress of the IST service; nullopt when it cannot be read. */
static std::optional<bool> ist_in_progress()
{
    try
    {
        auto bus = sdbusplus::bus::new_default_system();
        auto call = bus.new_method_call(
            ist_service, ist_path, "org.freedesktop.DBus.Properties", "Get");
        call.append(ist_state_iface, "IstInProgress");
        auto reply = bus.call(
            call,
            std::chrono::duration_cast<std::chrono::microseconds>(dbus_timeout)
                .count());
        std::variant<bool> value;
        reply.read(value);
        return std::get<bool>(value);
    }
    catch (const sdbusplus::exception_t& e)
    {
        lg2::info("IST: state not available ({ERROR}); keeping markers",
                  "ERROR", e.what());
        return std::nullopt;
    }
}

/** @brief A marker name is a single file name in the marker directory. */
static bool valid_name(std::string_view name)
{
    return !name.empty() && name != "." && name != ".." &&
           name.find('/') == std::string_view::npos;
}

} // namespace

int main(int argc, char** argv)
{
    if (argc != 3 || !valid_name(argv[2]))
    {
        lg2::error("IST: usage: ist-marker <create|remove> <MARKER_NAME>");
        return 1;
    }
    const std::string_view action = argv[1];
    const std::string name = argv[2];

    if (action == "create")
    {
        return ist_marker_assert(err_marker_dir, name) ? 0 : 1;
    }
    if (action == "remove")
    {
        return ist_marker_deassert(err_marker_dir, name, ist_in_progress) ? 0
                                                                          : 1;
    }
    lg2::error("IST: unknown action {ACTION}; use create or remove", "ACTION",
               action);
    return 1;
}
