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
#include <fcntl.h>
#include <unistd.h>

#include <ist_app.hpp>
#include <ist_errors.hpp>
#include <phosphor-logging/lg2.hpp>
#include <sdbusplus/asio/connection.hpp>
#include <sdbusplus/bus/match.hpp>
#include <sdbusplus/message/types.hpp>

#include <array>
#include <cerrno>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace ist_err = sdbusplus::error::com::nvidia::vera::ist;

static constexpr const char* config_path = "/etc/ist/platform_cfg.json";
static constexpr const char* sw_path_prefix =
    "/xyz/openbmc_project/inventory_software/";
static constexpr const char* nv_device_iface =
    "xyz.openbmc_project.Configuration.NvDevice";

// The D-Bus layer dup()s the FD into the reply message, so we own a
// now-redundant copy.  Post the close so it runs after the reply is
// fully built (i.e., after the handler returns).
static sdbusplus::message::unix_fd
    return_and_post_close(sdbusplus::message::unix_fd fd,
                          boost::asio::io_context& io)
{
    int raw_fd = static_cast<int>(fd);
    boost::asio::post(io, [raw_fd]() {
        if (::close(raw_fd) < 0)
        {
            lg2::error("IST: close fd {FD} failed: {ERRNO}", "FD", raw_fd,
                       "ERRNO", errno);
        }
    });
    return fd;
}

static sdbusplus::object_path start_ist_from_dbus(
    const std::shared_ptr<IstService>& service, int32_t sw_timeout_sec,
    const std::string& continue_on_fail, bool auto_reboot_on_complete,
    const std::string& test_list, const std::string& socket_list,
    const std::string& save_result_on_pass,
    const std::string& save_result_on_fail)
{
    ParamMap params;
    if (sw_timeout_sec > 0)
    {
        params["istSwTimeoutSec"] = static_cast<int>(sw_timeout_sec);
    }
    if (continue_on_fail != "Default" && !continue_on_fail.empty())
    {
        params["istContinueOnFail"] = (continue_on_fail == "Enable");
    }
    params["autoRebootOnComplete"] = auto_reboot_on_complete;
    if (!test_list.empty())
    {
        params["customTestList"] = test_list;
    }
    if (!socket_list.empty())
    {
        params["customSocketList"] = socket_list;
    }
    if (save_result_on_pass != "Default" && !save_result_on_pass.empty())
    {
        params["istSaveResOnPass"] = (save_result_on_pass == "Enable");
    }
    if (save_result_on_fail != "Default" && !save_result_on_fail.empty())
    {
        params["istSaveResOnFail"] = (save_result_on_fail == "Enable");
    }
    return {service->start_ist(params)};
}

using CpuPathsCb =
    std::move_only_function<void(const std::vector<std::string>&) const>;
// Reports nothing when the lookup itself failed, which a caller has to tell
// apart from a board that genuinely reports no CPUs.
using CpuLookupCb = std::move_only_function<void(
    const std::optional<std::vector<std::string>>&) const>;

static void report_cpus(const CpuLookupCb& done,
                        const boost::system::error_code& ec,
                        const std::vector<std::string>& paths)
{
    if (ec)
    {
        lg2::error("ObjectMapper CPU query failed: {ERROR}", "ERROR",
                   ec.message());
        done(std::nullopt);
        return;
    }
    done(paths);
}

// async_method_call deduces the reply types from the callback, so this has
// to stay a plain lambda rather than a bound function.
static void
    look_up_cpus(const std::shared_ptr<sdbusplus::asio::connection>& conn,
                 CpuLookupCb done)
{
    conn->async_method_call(
        [done = std::move(done)](const boost::system::error_code& ec,
                                 const std::vector<std::string>& paths) {
            report_cpus(done, ec, paths);
        },
        "xyz.openbmc_project.ObjectMapper",
        "/xyz/openbmc_project/object_mapper",
        "xyz.openbmc_project.ObjectMapper", "GetSubTreePaths",
        "/xyz/openbmc_project/inventory", 0,
        std::array<const char*, 1>{"xyz.openbmc_project.Inventory.Item.Cpu"});
}

// A run has to start from some list, so a failed lookup reads as no CPUs.
static void
    discover_cpus(const std::shared_ptr<sdbusplus::asio::connection>& conn,
                  CpuPathsCb done)
{
    look_up_cpus(conn,
                 [done = std::move(done)](
                     const std::optional<std::vector<std::string>>& paths) {
                     done(paths.value_or(std::vector<std::string>{}));
                 });
}

using CpuNameCb = std::move_only_function<void(const std::string&)>;
using NoCpuCb = std::move_only_function<void(CpuNameCb)>;

// Calls found with the name of the first of paths[i..] whose Kind is cpu,
// or none if there is no such record.
static void find_cpu(const std::shared_ptr<sdbusplus::asio::connection>& conn,
                     std::vector<std::string> paths, size_t i, CpuNameCb found,
                     NoCpuCb none)
{
    if (i == paths.size())
    {
        none(std::move(found));
        return;
    }
    const std::string path = paths[i];
    conn->async_method_call(
        [conn, paths = std::move(paths), i, found = std::move(found),
         none =
             std::move(none)](const boost::system::error_code& ec,
                              const std::variant<std::string>& kind) mutable {
            if (!ec && std::get<std::string>(kind) == "cpu")
            {
                found(sdbusplus::object_path(paths[i]).filename());
                return;
            }
            find_cpu(conn, std::move(paths), i + 1, std::move(found),
                     std::move(none));
        },
        "xyz.openbmc_project.EntityManager", path,
        "org.freedesktop.DBus.Properties", "Get", nv_device_iface, "Kind");
}

// Waits for entity-manager to publish a CPU NvDevice record (Kind cpu) and
// returns its name, retrying every few seconds, since this service can
// start before entity-manager has probed.
static void
    read_cpu_name(const std::shared_ptr<sdbusplus::asio::connection>& conn,
                  const std::shared_ptr<boost::asio::steady_timer>& timer,
                  CpuNameCb done)
{
    NoCpuCb retry = [conn, timer](CpuNameCb cb) {
        constexpr auto retry_delay = std::chrono::seconds(5);
        constexpr int missing_after_tries = 36; // 3 minutes
        static int tries = 0;
        if (++tries == 1)
        {
            lg2::info("IST: waiting for the entity-manager CPU records");
        }
        else if (tries == missing_after_tries)
        {
            lg2::error(
                "IST: no entity-manager CPU record after {SECONDS} s; the "
                "in-system test is unavailable on this board until it "
                "appears",
                "SECONDS", missing_after_tries * retry_delay.count());
        }
        timer->expires_after(retry_delay);
        timer->async_wait([conn, timer, cb = std::move(cb)](
                              const boost::system::error_code& ec) mutable {
            if (!ec)
            {
                read_cpu_name(conn, timer, std::move(cb));
            }
        });
    };
    conn->async_method_call(
        [conn, retry = std::move(retry),
         done = std::move(done)](const boost::system::error_code& ec,
                                 std::vector<std::string> paths) mutable {
            if (ec)
            {
                paths.clear();
            }
            find_cpu(conn, std::move(paths), 0, std::move(done),
                     std::move(retry));
        },
        "xyz.openbmc_project.ObjectMapper",
        "/xyz/openbmc_project/object_mapper",
        "xyz.openbmc_project.ObjectMapper", "GetSubTreePaths",
        "/xyz/openbmc_project/inventory", 0,
        std::array<const char*, 1>{nv_device_iface});
}

// Leave the published links alone when the lookup itself failed; an empty
// result means the CPUs really are gone.
static void publish_cpu_links(
    const std::shared_ptr<sdbusplus::asio::dbus_interface>& iface,
    const std::optional<std::vector<std::string>>& cpus)
{
    if (cpus)
    {
        iface->set_property("Associations", software_associations(*cpus));
    }
}

static void on_inventory_settled(
    const std::shared_ptr<sdbusplus::asio::connection>& conn,
    const std::shared_ptr<sdbusplus::asio::dbus_interface>& iface,
    const boost::system::error_code& ec)
{
    if (ec)
    {
        return;
    }
    look_up_cpus(conn, std::bind_front(publish_cpu_links, iface));
}

// The CPUs appear in a burst, so let the inventory settle before asking.
static constexpr auto cpu_settle_delay = std::chrono::seconds(2);

static void refresh_cpu_links(
    const std::shared_ptr<sdbusplus::asio::connection>& conn,
    const std::shared_ptr<boost::asio::steady_timer>& timer,
    const std::shared_ptr<sdbusplus::asio::dbus_interface>& iface)
{
    timer->expires_after(cpu_settle_delay);
    timer->async_wait(std::bind_front(on_inventory_settled, conn, iface));
}

int main(int, char**)
{
    boost::asio::io_context io;
    std::shared_ptr<sdbusplus::asio::connection> conn =
        std::make_shared<sdbusplus::asio::connection>(io);
    sdbusplus::asio::object_server server(conn);

    IstPlatformConfig platform_cfg;
    if (!parse_platform_config(platform_cfg, config_path))
    {
        lg2::error("IST: failed to parse platform config, exiting");
        return 1;
    }

    // Run the loop only until a CPU record arrives; the rest of startup
    // needs softwareInventoryId for the object path.
    std::optional<std::string> cpu_name;
    read_cpu_name(conn, std::make_shared<boost::asio::steady_timer>(io),
                  [&](const std::string& name) {
                      cpu_name = name;
                      io.stop();
                  });
    io.run();
    io.restart();
    if (!cpu_name || !apply_cpu_name(platform_cfg, *cpu_name))
    {
        lg2::error("IST: no usable entity-manager CPU record, exiting");
        return 1;
    }

    std::string sw_path = sw_path_prefix + platform_cfg.software_inventory_id;

    static constexpr const char* ist_path = "/com/nvidia/vera/ist";

    std::shared_ptr<IstService> service = IstService::create(
        io, make_dbus_state_publisher(server, conn, sw_path, ist_path),
        make_hook_runner(io), make_host_power_monitor(io, conn),
        make_itm_runner(io));

    if (!service->initialize(std::move(platform_cfg)))
    {
        lg2::error("IST: failed to initialize, exiting");
        return 1;
    }

    service->set_results_fd_callback(
        [weak = std::weak_ptr<IstService>(service), &io]() {
            auto svc = weak.lock();
            if (!svc)
            {
                throw ist_err::InternalFailure{};
            }
            return return_and_post_close(svc->get_results_fd(), io);
        });

    service->set_cpu_discoverer(std::bind_front(discover_cpus, conn));

    // D-Bus control interface
    std::shared_ptr<sdbusplus::asio::dbus_interface> control_iface =
        server.add_interface(ist_path, "xyz.openbmc_project.ist.Control");
    control_iface->register_method(
        "StartIST",
        [service](int32_t sw_timeout_sec, const std::string& continue_on_fail,
                  bool auto_reboot_on_complete, const std::string& test_list,
                  const std::string& socket_list,
                  const std::string& save_result_on_pass,
                  const std::string& save_result_on_fail) {
            return start_ist_from_dbus(
                service, sw_timeout_sec, continue_on_fail,
                auto_reboot_on_complete, test_list, socket_list,
                save_result_on_pass, save_result_on_fail);
        });
    control_iface->initialize();

    // Software update interface
    std::shared_ptr<sdbusplus::asio::dbus_interface> update_iface =
        server.add_interface(sw_path, "xyz.openbmc_project.Software.Update");
    update_iface->register_property(
        "AllowedApplyTimes",
        std::set<std::string>{std::string(k_apply_time_immediate),
                              std::string(k_apply_time_on_reset)});
    update_iface->register_method(
        "StartUpdate", [service](sdbusplus::message::unix_fd image,
                                 const std::string& apply_time) {
            // The received fd is owned by the inbound D-Bus message and will be
            // closed once this handler returns.  The async upload outlives the
            // handler, so take our own close-on-exec copy to keep the read end
            // of the pipe alive independently of the message lifetime.
            UniqueFd owned(
                ::fcntl(static_cast<int>(image), F_DUPFD_CLOEXEC, 0));
            if (owned.get() < 0)
            {
                throw ist_err::InternalFailure{};
            }
            return sdbusplus::object_path(
                service->start_update(owned.release(), apply_time));
        });
    update_iface->initialize();

    std::shared_ptr<sdbusplus::asio::dbus_interface> asset_iface =
        server.add_interface(sw_path,
                             "xyz.openbmc_project.Inventory.Decorator.Asset");
    asset_iface->register_property("Manufacturer", std::string("NVIDIA"));
    asset_iface->initialize();

    std::shared_ptr<sdbusplus::asio::dbus_interface> assoc_iface =
        server.add_interface(sw_path,
                             "xyz.openbmc_project.Association.Definitions");
    assoc_iface->register_property("Associations", software_associations({}));
    assoc_iface->initialize();

    std::shared_ptr<boost::asio::steady_timer> cpu_timer =
        std::make_shared<boost::asio::steady_timer>(io);
    std::function<void(sdbusplus::message_t&)> on_inventory_change =
        [conn, cpu_timer, assoc_iface](sdbusplus::message_t&) {
            refresh_cpu_links(conn, cpu_timer, assoc_iface);
        };
    sdbusplus::bus::match_t cpus_added(
        *conn,
        "type='signal',interface='org.freedesktop.DBus.ObjectManager',"
        "member='InterfacesAdded',arg0path='/xyz/openbmc_project/inventory/'",
        on_inventory_change);
    sdbusplus::bus::match_t cpus_removed(
        *conn,
        "type='signal',interface='org.freedesktop.DBus.ObjectManager',"
        "member='InterfacesRemoved',arg0path='/xyz/openbmc_project/inventory/'",
        on_inventory_change);
    refresh_cpu_links(conn, cpu_timer, assoc_iface);

    conn->request_name("com.nvidia.vera.ist");
    io.run();
}
