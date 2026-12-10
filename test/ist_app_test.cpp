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
#include <archive.h>
#include <archive_entry.h>
#include <sys/socket.h>
#include <unistd.h>

#include <boost/asio/steady_timer.hpp>
#include <ist_app.hpp>
#include <ist_errors.hpp>
#include <ist_results.hpp>
#include <sdbusplus/exception.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <vector>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

namespace fs = std::filesystem;
using ::testing::ElementsAre;
using ::testing::NiceMock;
using ::testing::StrEq;

namespace ist_err = sdbusplus::error::com::nvidia::vera::ist;

using DoneCb = std::move_only_function<void(bool) const>;
using ItmDoneCb = std::move_only_function<void(int) const>;
using ProgressCb = std::move_only_function<void(uint8_t) const>;

static std::pair<int, int> make_upload_socket_pair()
{
    int fds[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) != 0)
    {
        throw std::system_error(errno, std::generic_category(), "socketpair");
    }
    return {fds[0], fds[1]};
}

// ----------------
// Mock implementations for dependency injection
// ----------------

class MockHookRunner : public HookRunner
{
  public:
    MOCK_METHOD(void, set_log_file, (LogFile & log), (override));
    MOCK_METHOD(void, async_run,
                (const std::string& cmd, std::string what,
                 std::move_only_function<void(bool ok) const> done,
                 std::vector<std::string> args, std::chrono::seconds timeout),
                (override));
};

class MockHostPowerMonitor : public HostPowerMonitor
{
  public:
    MOCK_METHOD(void, async_wait_for_power_cycle,
                (std::move_only_function<void(bool ok) const> done),
                (override));
};

class MockItmRunner : public ItmRunner
{
  public:
    MOCK_METHOD(void, async_run,
                (const IstTestConfig& cfg,
                 const IstPlatformConfig& platform_cfg,
                 std::move_only_function<void(int exit_code) const> done,
                 std::move_only_function<void(uint8_t) const> on_progress),
                (override));
};

class MockStatePublisher : public StatePublisher
{
  public:
    MOCK_METHOD(void, create_run_object,
                (const std::string& run_path, ResultsFdCb results_fd_cb),
                (override));
    MOCK_METHOD(void, remove_run_object, (), (override));
    MOCK_METHOD(void, publish, (const IstState& state), (override));
    MOCK_METHOD(void, re_signal_stage, (), (override));
    MOCK_METHOD(void, publish_progress, (uint8_t progress), (override));
    MOCK_METHOD(void, publish_version, (const std::string& version),
                (override));
    MOCK_METHOD(void, publish_activation, (std::string_view state), (override));
    MOCK_METHOD(void, create_activation_progress, (), (override));
    MOCK_METHOD(void, publish_activation_progress, (uint8_t progress),
                (override));
    MOCK_METHOD(void, remove_activation_progress, (), (override));
    MOCK_METHOD(void, emit_event_log,
                (const std::string& message, const std::string& severity,
                 (const std::map<std::string, std::string>& additional_data)),
                (override));
};

// ----------------
// Pure unit tests (no D-Bus needed)
// ----------------

TEST(IstStageTest, AllStagesToString)
{
    EXPECT_EQ(ist_stage_to_string(IstStage::idle), "Idle");
    EXPECT_EQ(ist_stage_to_string(IstStage::collateral_verification),
              "CollateralVerification");
    EXPECT_EQ(ist_stage_to_string(IstStage::pending_ist_boot),
              "PendingISTBoot");
    EXPECT_EQ(ist_stage_to_string(IstStage::pending_power_cycle),
              "PendingPowerCycle");
    EXPECT_EQ(ist_stage_to_string(IstStage::running_ist), "RunningIST");
    EXPECT_EQ(ist_stage_to_string(IstStage::cleanup), "Cleanup");
}

TEST(IstStatusTest, AllStatusesToString)
{
    EXPECT_EQ(ist_status_to_string(IstStatus::in_progress), "InProgress");
    EXPECT_EQ(ist_status_to_string(IstStatus::completed), "Completed");
    EXPECT_EQ(ist_status_to_string(IstStatus::failed), "Failed");
    EXPECT_EQ(ist_status_to_string(IstStatus::aborted), "Aborted");
}

TEST(IstStateTest, DefaultValues)
{
    IstState state;
    EXPECT_EQ(state.progress, 0);
    EXPECT_EQ(state.status, IstStatus::completed);
    EXPECT_EQ(state.stage, IstStage::idle);
}

TEST(IstTestConfigTest, DefaultValues)
{
    IstTestConfig cfg;
    EXPECT_FALSE(cfg.custom_test_list.has_value());
    EXPECT_FALSE(cfg.custom_socket_list.has_value());
    EXPECT_FALSE(cfg.sw_timeout_sec.has_value());
    EXPECT_FALSE(cfg.continue_on_fail.has_value());
    EXPECT_FALSE(cfg.save_res_on_fail.has_value());
    EXPECT_FALSE(cfg.save_res_on_pass.has_value());
    EXPECT_FALSE(cfg.auto_reboot_on_complete);
}

TEST(IstPlatformConfigTest, DefaultValues)
{
    IstPlatformConfig cfg;
    EXPECT_TRUE(cfg.software_inventory_id.empty());
    EXPECT_TRUE(cfg.hook_dir.empty());
    EXPECT_TRUE(cfg.hooks.ist_boot_assert.empty());
    EXPECT_TRUE(cfg.hooks.ist_boot_deassert.empty());
    EXPECT_TRUE(cfg.hooks.reset_system.empty());
    EXPECT_TRUE(cfg.hooks.error_check.empty());
    EXPECT_TRUE(cfg.storage.vector_mount_path.empty());
    EXPECT_TRUE(cfg.storage.vector_storage_path.empty());
    EXPECT_TRUE(cfg.storage.result_storage_path.empty());
    EXPECT_TRUE(cfg.itm_lib_dir.empty());
    EXPECT_EQ(cfg.transfer_inactivity_timeout, std::chrono::seconds(60));
    EXPECT_EQ(cfg.transfer_progress_interval, std::chrono::seconds(120));
}

// ----------------
// resolveItmPaths tests
// ----------------

TEST(ResolveItmPathsTest, EmptyVectorMountPathIsNoop)
{
    IstPlatformConfig cfg;
    cfg.arch_sub_dir = "aarch64";
    fs::path original = cfg.itm_binary_path;
    resolve_itm_paths(cfg);
    EXPECT_EQ(cfg.itm_binary_path, original);
    EXPECT_TRUE(cfg.itm_lib_dir.empty());
}

TEST(ResolveItmPathsTest, FallsBackToFlatLayoutWhenNoArchSubDir)
{
    auto tmp_dir = fs::temp_directory_path() /
                   ("resolve_test_flat_" + std::to_string(getpid()));
    fs::create_directories(tmp_dir / "vectors");

    IstPlatformConfig cfg;
    cfg.storage.vector_mount_path = tmp_dir / "vectors";
    resolve_itm_paths(cfg);

    EXPECT_EQ(cfg.itm_binary_path, tmp_dir / "vectors" / "kist_itm");
    EXPECT_TRUE(cfg.itm_lib_dir.empty());

    fs::remove_all(tmp_dir);
}

TEST(ResolveItmPathsTest, FallsBackToFlatLayoutWhenArchDirMissing)
{
    auto tmp_dir = fs::temp_directory_path() /
                   ("resolve_test_missing_" + std::to_string(getpid()));
    fs::create_directories(tmp_dir / "vectors");

    IstPlatformConfig cfg;
    cfg.storage.vector_mount_path = tmp_dir / "vectors";
    cfg.arch_sub_dir = "aarch64";
    resolve_itm_paths(cfg);

    EXPECT_EQ(cfg.itm_binary_path, tmp_dir / "vectors" / "kist_itm");
    EXPECT_TRUE(cfg.itm_lib_dir.empty());

    fs::remove_all(tmp_dir);
}

TEST(ResolveItmPathsTest, UsesArchSpecificPathsWhenArchDirExists)
{
    auto tmp_dir = fs::temp_directory_path() /
                   ("resolve_test_arch_" + std::to_string(getpid()));
    fs::create_directories(tmp_dir / "vectors" / "kist_itm" / "aarch64" /
                           "bin");
    fs::create_directories(tmp_dir / "vectors" / "kist_itm" / "aarch64" /
                           "lib");

    IstPlatformConfig cfg;
    cfg.storage.vector_mount_path = tmp_dir / "vectors";
    cfg.arch_sub_dir = "aarch64";
    resolve_itm_paths(cfg);

    EXPECT_EQ(cfg.itm_binary_path, tmp_dir / "vectors" / "kist_itm" /
                                       "aarch64" / "bin" / "kist_itm");
    EXPECT_EQ(cfg.itm_lib_dir,
              tmp_dir / "vectors" / "kist_itm" / "aarch64" / "lib");

    fs::remove_all(tmp_dir);
}

TEST(ResolveItmPathsTest, ClearsLibDirOnFallback)
{
    auto tmp_dir = fs::temp_directory_path() /
                   ("resolve_test_clear_" + std::to_string(getpid()));
    fs::create_directories(tmp_dir / "vectors" / "kist_itm" / "aarch64" /
                           "bin");
    fs::create_directories(tmp_dir / "vectors" / "kist_itm" / "aarch64" /
                           "lib");

    IstPlatformConfig cfg;
    cfg.storage.vector_mount_path = tmp_dir / "vectors";
    cfg.arch_sub_dir = "aarch64";
    resolve_itm_paths(cfg);
    EXPECT_FALSE(cfg.itm_lib_dir.empty());

    // Simulate fallback by removing the arch dir and re-resolving
    fs::remove_all(tmp_dir / "vectors" / "kist_itm" / "aarch64");
    resolve_itm_paths(cfg);

    EXPECT_EQ(cfg.itm_binary_path, tmp_dir / "vectors" / "kist_itm");
    EXPECT_TRUE(cfg.itm_lib_dir.empty());

    fs::remove_all(tmp_dir);
}

// ----------------
// IstService test fixture
// ----------------

class IstServiceTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        // Create unique temp directory
        tmp_dir_ = fs::temp_directory_path() /
                   ("ist_test_" + std::to_string(getpid()) + "_" +
                    std::to_string(counter++));
        fs::create_directories(tmp_dir_ / "vectors" / "GOLDEN_RES");
        fs::create_directories(tmp_dir_ / "storage");
        fs::create_directories(tmp_dir_ / "results");
        fs::create_directories(tmp_dir_ / "hooks");

        // Create expected collateral so start_ist() passes verification
        std::ofstream itm_stub(tmp_dir_ / "vectors" / "kist_itm");
        std::ofstream itm_sig_stub(tmp_dir_ / "vectors" / "kist_itm.sig");
        std::ofstream key_stub(tmp_dir_ / "verify_key.pem");
        std::ofstream golden_stub(tmp_dir_ / "vectors" / "GOLDEN_RES" /
                                  "placeholder");

        // Create hook files so canonical() can resolve them
        for (const auto& name : {"assert.sh", "deassert.sh", "reset.sh"})
        {
            std::ofstream(tmp_dir_ / "hooks" / name);
        }

        // Write a valid platform config
        config_path_ = (tmp_dir_ / "platform_cfg.json").string();
        write_config(R"({
            "hookDirectory": ")" +
                     (tmp_dir_ / "hooks").string() + R"(",
            "hookPaths": {
                "istBootAssert": ")" +
                     (tmp_dir_ / "hooks/assert.sh").string() + R"(",
                "istBootDeassert": ")" +
                     (tmp_dir_ / "hooks/deassert.sh").string() + R"(",
                "resetSystem": ")" +
                     (tmp_dir_ / "hooks/reset.sh").string() + R"("
            },
            "storageConfig": {
                "vectorMountPath": ")" +
                     (tmp_dir_ / "vectors").string() + R"(",
                "vectorStoragePath": ")" +
                     (tmp_dir_ / "storage").string() + R"(",
                "resultStoragePath": ")" +
                     (tmp_dir_ / "results").string() + R"("
            },
            "softwareInventoryId": "IST_Vectors"
        })");

        create_service();
    }

    void create_service()
    {
        auto publisher = std::make_unique<NiceMock<MockStatePublisher>>();
        auto hook_runner = std::make_unique<NiceMock<MockHookRunner>>();
        auto power_monitor = std::make_shared<NiceMock<MockHostPowerMonitor>>();
        auto itm_runner = std::make_unique<NiceMock<MockItmRunner>>();

        publisher_ = publisher.get();
        hook_runner_ = hook_runner.get();
        power_monitor_ = power_monitor.get();
        itm_runner_ = itm_runner.get();

        service_ = IstService::create(
            io_, std::move(publisher), std::move(hook_runner),
            std::move(power_monitor), std::move(itm_runner));
    }

    bool init_from_file(const std::string& path)
    {
        IstPlatformConfig cfg;
        if (!parse_platform_config(cfg, path, (tmp_dir_ / "hooks").string()))
        {
            return false;
        }
        cfg.signing_key_path = tmp_dir_ / "verify_key.pem";
        service_->set_signature_verifier(
            [](const IstPlatformConfig&, DoneCb cb) { cb(true); });
        return service_->initialize(std::move(cfg));
    }

    void write_config(const std::string& content)
    {
        std::ofstream f(config_path_);
        f << content;
    }

    void TearDown() override
    {
        service_.reset();
        fs::remove_all(tmp_dir_);
    }

    boost::asio::io_context io_;
    std::shared_ptr<IstService> service_;

    MockStatePublisher* publisher_ = nullptr;
    MockHookRunner* hook_runner_ = nullptr;
    MockHostPowerMonitor* power_monitor_ = nullptr;
    MockItmRunner* itm_runner_ = nullptr;

    fs::path tmp_dir_;
    std::string config_path_;

    std::string start_ist(const ParamMap& params = {})
    {
        auto path = service_->start_ist(params);
        io_.run();
        io_.restart();
        return path;
    }

    // The archiver removes each file once it is in the tarball, so a member
    // can only be read back out of the archive itself.
    std::string read_from_results_tar(const std::string& member)
    {
        static constexpr std::size_t k_archive_block_size = 16384;
        static constexpr std::size_t k_archive_read_buf_size = 4096;

        archive* ar = archive_read_new();
        archive_read_support_filter_all(ar);
        archive_read_support_format_all(ar);

        std::string path =
            (tmp_dir_ / "results" / "ist_results.tar.gz").string();
        if (archive_read_open_filename(ar, path.c_str(),
                                       k_archive_block_size) != ARCHIVE_OK)
        {
            archive_read_free(ar);
            return {};
        }

        std::string content;
        archive_entry* entry = nullptr;
        while (archive_read_next_header(ar, &entry) == ARCHIVE_OK)
        {
            if (member != archive_entry_pathname(entry))
            {
                continue;
            }
            std::array<char, k_archive_read_buf_size> buf{};
            la_ssize_t n = 0;
            while ((n = archive_read_data(ar, buf.data(), buf.size())) > 0)
            {
                content.append(buf.data(), static_cast<size_t>(n));
            }
            break;
        }

        archive_read_free(ar);
        return content;
    }

    int begin_start_update(std::string* object_path = nullptr)
    {
        auto [readFd, writeFd] = make_upload_socket_pair();
        std::string path =
            service_->start_update(readFd, k_apply_time_immediate);
        if (object_path != nullptr)
        {
            *object_path = std::move(path);
        }
        return writeFd;
    }

    static inline int counter = 0;
};

// ----------------
// Initialize tests
// ----------------

TEST_F(IstServiceTest, InitializeValidConfig)
{
    EXPECT_TRUE(init_from_file(config_path_));
}

TEST_F(IstServiceTest, InitializeInvalidPath)
{
    EXPECT_FALSE(init_from_file("/nonexistent/path.json"));
}

TEST_F(IstServiceTest, InitializeMalformedJson)
{
    write_config("not valid json {{{");
    EXPECT_FALSE(init_from_file(config_path_));
}

TEST_F(IstServiceTest, InitializeMissingHookDirectory)
{
    write_config(R"({ "storageConfig": {} })");
    EXPECT_FALSE(init_from_file(config_path_));
}

TEST_F(IstServiceTest, InitializeRejectsDoubleInit)
{
    EXPECT_TRUE(init_from_file(config_path_));
    EXPECT_FALSE(init_from_file(config_path_));
}

TEST_F(IstServiceTest, SoftwareInventoryIdMissingFails)
{
    write_config(R"({
        "hookDirectory": ")" +
                 (tmp_dir_ / "hooks").string() + R"(",
        "hookPaths": {
            "istBootAssert": ")" +
                 (tmp_dir_ / "hooks/assert.sh").string() + R"(",
            "istBootDeassert": ")" +
                 (tmp_dir_ / "hooks/deassert.sh").string() + R"(",
            "resetSystem": ")" +
                 (tmp_dir_ / "hooks/reset.sh").string() + R"("
        },
        "storageConfig": {
            "vectorMountPath": ")" +
                 (tmp_dir_ / "vectors").string() + R"(",
            "vectorStoragePath": ")" +
                 (tmp_dir_ / "storage").string() + R"(",
            "resultStoragePath": ")" +
                 (tmp_dir_ / "results").string() + R"("
        }
    })");
    EXPECT_FALSE(init_from_file(config_path_));
}

TEST_F(IstServiceTest, SoftwareInventoryIdCustomValue)
{
    write_config(R"({
        "hookDirectory": ")" +
                 (tmp_dir_ / "hooks").string() + R"(",
        "hookPaths": {
            "istBootAssert": ")" +
                 (tmp_dir_ / "hooks/assert.sh").string() + R"(",
            "istBootDeassert": ")" +
                 (tmp_dir_ / "hooks/deassert.sh").string() + R"(",
            "resetSystem": ")" +
                 (tmp_dir_ / "hooks/reset.sh").string() + R"("
        },
        "storageConfig": {
            "vectorMountPath": ")" +
                 (tmp_dir_ / "vectors").string() + R"(",
            "vectorStoragePath": ")" +
                 (tmp_dir_ / "storage").string() + R"(",
            "resultStoragePath": ")" +
                 (tmp_dir_ / "results").string() + R"("
        },
        "softwareInventoryId": "Custom_Vectors"
    })");
    EXPECT_TRUE(init_from_file(config_path_));
    EXPECT_EQ(service_->software_inventory_id(), "Custom_Vectors");
}

TEST_F(IstServiceTest, SoftwareInventoryIdRejectsInvalidChars)
{
    write_config(R"({
        "hookDirectory": ")" +
                 (tmp_dir_ / "hooks").string() + R"(",
        "hookPaths": {
            "istBootAssert": ")" +
                 (tmp_dir_ / "hooks/assert.sh").string() + R"(",
            "istBootDeassert": ")" +
                 (tmp_dir_ / "hooks/deassert.sh").string() + R"(",
            "resetSystem": ")" +
                 (tmp_dir_ / "hooks/reset.sh").string() + R"("
        },
        "storageConfig": {
            "vectorMountPath": ")" +
                 (tmp_dir_ / "vectors").string() + R"(",
            "vectorStoragePath": ")" +
                 (tmp_dir_ / "storage").string() + R"(",
            "resultStoragePath": ")" +
                 (tmp_dir_ / "results").string() + R"("
        },
        "softwareInventoryId": "bad/path"
    })");
    EXPECT_FALSE(init_from_file(config_path_));
}

TEST_F(IstServiceTest, SoftwareInventoryIdRejectsDash)
{
    write_config(R"({
        "hookDirectory": ")" +
                 (tmp_dir_ / "hooks").string() + R"(",
        "hookPaths": {
            "istBootAssert": ")" +
                 (tmp_dir_ / "hooks/assert.sh").string() + R"(",
            "istBootDeassert": ")" +
                 (tmp_dir_ / "hooks/deassert.sh").string() + R"(",
            "resetSystem": ")" +
                 (tmp_dir_ / "hooks/reset.sh").string() + R"("
        },
        "storageConfig": {
            "vectorMountPath": ")" +
                 (tmp_dir_ / "vectors").string() + R"(",
            "vectorStoragePath": ")" +
                 (tmp_dir_ / "storage").string() + R"(",
            "resultStoragePath": ")" +
                 (tmp_dir_ / "results").string() + R"("
        },
        "softwareInventoryId": "bad-id"
    })");
    EXPECT_FALSE(init_from_file(config_path_));
}

TEST_F(IstServiceTest, SoftwareInventoryIdRejectsSpace)
{
    write_config(R"({
        "hookDirectory": ")" +
                 (tmp_dir_ / "hooks").string() + R"(",
        "hookPaths": {
            "istBootAssert": ")" +
                 (tmp_dir_ / "hooks/assert.sh").string() + R"(",
            "istBootDeassert": ")" +
                 (tmp_dir_ / "hooks/deassert.sh").string() + R"(",
            "resetSystem": ")" +
                 (tmp_dir_ / "hooks/reset.sh").string() + R"("
        },
        "storageConfig": {
            "vectorMountPath": ")" +
                 (tmp_dir_ / "vectors").string() + R"(",
            "vectorStoragePath": ")" +
                 (tmp_dir_ / "storage").string() + R"(",
            "resultStoragePath": ")" +
                 (tmp_dir_ / "results").string() + R"("
        },
        "softwareInventoryId": "bad id"
    })");
    EXPECT_FALSE(init_from_file(config_path_));
}

TEST_F(IstServiceTest, SoftwareInventoryIdRejectsDot)
{
    write_config(R"({
        "hookDirectory": ")" +
                 (tmp_dir_ / "hooks").string() + R"(",
        "hookPaths": {
            "istBootAssert": ")" +
                 (tmp_dir_ / "hooks/assert.sh").string() + R"(",
            "istBootDeassert": ")" +
                 (tmp_dir_ / "hooks/deassert.sh").string() + R"(",
            "resetSystem": ")" +
                 (tmp_dir_ / "hooks/reset.sh").string() + R"("
        },
        "storageConfig": {
            "vectorMountPath": ")" +
                 (tmp_dir_ / "vectors").string() + R"(",
            "vectorStoragePath": ")" +
                 (tmp_dir_ / "storage").string() + R"(",
            "resultStoragePath": ")" +
                 (tmp_dir_ / "results").string() + R"("
        },
        "softwareInventoryId": "bad.id"
    })");
    EXPECT_FALSE(init_from_file(config_path_));
}

TEST_F(IstServiceTest, SoftwareInventoryIdRejectsEmpty)
{
    write_config(R"({
        "hookDirectory": ")" +
                 (tmp_dir_ / "hooks").string() + R"(",
        "hookPaths": {
            "istBootAssert": ")" +
                 (tmp_dir_ / "hooks/assert.sh").string() + R"(",
            "istBootDeassert": ")" +
                 (tmp_dir_ / "hooks/deassert.sh").string() + R"(",
            "resetSystem": ")" +
                 (tmp_dir_ / "hooks/reset.sh").string() + R"("
        },
        "storageConfig": {
            "vectorMountPath": ")" +
                 (tmp_dir_ / "vectors").string() + R"(",
            "vectorStoragePath": ")" +
                 (tmp_dir_ / "storage").string() + R"(",
            "resultStoragePath": ")" +
                 (tmp_dir_ / "results").string() + R"("
        },
        "softwareInventoryId": ""
    })");
    EXPECT_FALSE(init_from_file(config_path_));
}

TEST_F(IstServiceTest, SoftwareInventoryIdAcceptsUnderscoresAndDigits)
{
    write_config(R"({
        "hookDirectory": ")" +
                 (tmp_dir_ / "hooks").string() + R"(",
        "hookPaths": {
            "istBootAssert": ")" +
                 (tmp_dir_ / "hooks/assert.sh").string() + R"(",
            "istBootDeassert": ")" +
                 (tmp_dir_ / "hooks/deassert.sh").string() + R"(",
            "resetSystem": ")" +
                 (tmp_dir_ / "hooks/reset.sh").string() + R"("
        },
        "storageConfig": {
            "vectorMountPath": ")" +
                 (tmp_dir_ / "vectors").string() + R"(",
            "vectorStoragePath": ")" +
                 (tmp_dir_ / "storage").string() + R"(",
            "resultStoragePath": ")" +
                 (tmp_dir_ / "results").string() + R"("
        },
        "softwareInventoryId": "___123___"
    })");
    EXPECT_TRUE(init_from_file(config_path_));
    EXPECT_EQ(service_->software_inventory_id(), "___123___");
}

TEST(SoftwareAssociationsTest, AlwaysUpdateable)
{
    EXPECT_THAT(software_associations({}),
                ElementsAre(Association{"software_version", "updateable",
                                        "/xyz/openbmc_project/software"}));
}

TEST(SoftwareAssociationsTest, OneInventoryLinkPerCpu)
{
    EXPECT_THAT(
        software_associations({"/xyz/openbmc_project/inventory/system/cpu/"
                               "CPU_0",
                               "/xyz/openbmc_project/inventory/system/cpu/"
                               "CPU_1"}),
        ElementsAre(::testing::_,
                    Association{"inventory", "software",
                                "/xyz/openbmc_project/inventory/system/cpu/"
                                "CPU_0"},
                    Association{"inventory", "software",
                                "/xyz/openbmc_project/inventory/system/cpu/"
                                "CPU_1"}));
}

// A socket is exposed under both .../system/component/CPU_0 and
// .../system/cpu/CPU_0, and both carry Inventory.Item.Cpu.  Linking each
// would make the resource name the same processor twice.
TEST(SoftwareAssociationsTest, CollapsesRepeatedSockets)
{
    EXPECT_THAT(
        software_associations({"/xyz/openbmc_project/inventory/system/"
                               "component/CPU_0",
                               "/xyz/openbmc_project/inventory/system/cpu/"
                               "CPU_0"}),
        ElementsAre(::testing::_,
                    Association{"inventory", "software",
                                "/xyz/openbmc_project/inventory/system/"
                                "component/CPU_0"}));
}

TEST(OrderCpuPathsTest, ProcessorsComeBeforeChassis)
{
    const std::string cpu = "xyz.openbmc_project.Inventory.Item.Cpu";
    const std::string chassis = "xyz.openbmc_project.Inventory.Item.Chassis";
    const InventorySubTree tree = {
        {"/xyz/openbmc_project/inventory/system/component/CPU_0",
         {{"xyz.openbmc_project.EntityManager", {cpu, chassis}}}},
        {"/xyz/openbmc_project/inventory/system/cpu/CPU_0",
         {{"xyz.openbmc_project.NvidiaInfo", {cpu}}}}};

    const std::vector<std::string> ordered = order_cpu_paths(tree);

    EXPECT_THAT(ordered,
                ElementsAre("/xyz/openbmc_project/inventory/system/cpu/CPU_0",
                            "/xyz/openbmc_project/inventory/system/component/"
                            "CPU_0"));
    EXPECT_THAT(
        software_associations(ordered),
        ElementsAre(::testing::_, Association{"inventory", "software",
                                              "/xyz/openbmc_project/inventory/"
                                              "system/cpu/CPU_0"}));
}

TEST(OrderCpuPathsTest, BoardBackedCpuComesAfterPlainCpu)
{
    const std::string cpu = "xyz.openbmc_project.Inventory.Item.Cpu";
    const std::string board = "xyz.openbmc_project.Inventory.Item.Board";
    const InventorySubTree tree = {
        {"/xyz/openbmc_project/inventory/system/board/CPU_0",
         {{"xyz.openbmc_project.EntityManager", {cpu, board}}}},
        {"/xyz/openbmc_project/inventory/system/cpu/CPU_0",
         {{"xyz.openbmc_project.NvidiaInfo", {cpu}}}}};

    EXPECT_THAT(order_cpu_paths(tree),
                ElementsAre("/xyz/openbmc_project/inventory/system/cpu/CPU_0",
                            "/xyz/openbmc_project/inventory/system/board/"
                            "CPU_0"));
}

TEST(OrderCpuPathsTest, ChassisFromAnotherServiceStillCounts)
{
    const InventorySubTree tree = {
        {"/xyz/openbmc_project/inventory/system/component/CPU_0",
         {{"xyz.openbmc_project.NvidiaInfo",
           {"xyz.openbmc_project.Inventory.Item.Cpu"}},
          {"xyz.openbmc_project.EntityManager",
           {"xyz.openbmc_project.Inventory.Item.Chassis"}}}},
        {"/xyz/openbmc_project/inventory/system/cpu/CPU_0",
         {{"xyz.openbmc_project.NvidiaInfo",
           {"xyz.openbmc_project.Inventory.Item.Cpu"}}}}};

    EXPECT_THAT(order_cpu_paths(tree),
                ElementsAre("/xyz/openbmc_project/inventory/system/cpu/CPU_0",
                            "/xyz/openbmc_project/inventory/system/component/"
                            "CPU_0"));
}

TEST(OrderCpuPathsTest, KeepsAChassisOnlyCpu)
{
    const InventorySubTree tree = {
        {"/xyz/openbmc_project/inventory/system/component/CPU_0",
         {{"xyz.openbmc_project.EntityManager",
           {"xyz.openbmc_project.Inventory.Item.Cpu",
            "xyz.openbmc_project.Inventory.Item.Board"}}}}};

    EXPECT_THAT(order_cpu_paths(tree),
                ElementsAre("/xyz/openbmc_project/inventory/system/component/"
                            "CPU_0"));
    EXPECT_THAT(order_cpu_paths({}), ::testing::IsEmpty());
}

TEST(SoftwareAssociationsTest, SkipsPathsWithoutASocketNumber)
{
    EXPECT_THAT(software_associations(
                    {"/xyz/openbmc_project/inventory/system/chassis/CPU0"}),
                ElementsAre(::testing::_));
}

TEST_F(IstServiceTest, StartUpdateBeforeInitializeThrows)
{
    EXPECT_THROW(service_->start_update(-1, k_apply_time_immediate),
                 ist_err::Unavailable);
}

TEST_F(IstServiceTest, InitializeRejectsHookOutsideHookDir)
{
    write_config(R"({
        "hookDirectory": ")" +
                 (tmp_dir_ / "hooks").string() + R"(",
        "hookPaths": {
            "istBootAssert": "/etc/shadow"
        },
        "storageConfig": {},
        "softwareInventoryId": "IST_Vectors"
    })");
    EXPECT_FALSE(init_from_file(config_path_));
}

// ----------------
// StartIST tests
// ----------------

TEST_F(IstServiceTest, StartIstRejectsWhenInProgress)
{
    init_from_file(config_path_);

    ParamMap params;
    std::string run_path = start_ist(params);
    EXPECT_FALSE(run_path.empty());
    EXPECT_EQ(service_->state().status, IstStatus::in_progress);

    ParamMap params2;
    EXPECT_THROW(service_->start_ist(params2),
                 sdbusplus::exception::SdBusError);
}

TEST_F(IstServiceTest, StartIstRejectsWhileUpdateInProgress)
{
    init_from_file(config_path_);
    int fd = begin_start_update();

    ParamMap params;
    EXPECT_THROW(service_->start_ist(params), sdbusplus::exception::SdBusError);
    EXPECT_EQ(service_->state().stage, IstStage::idle);

    ::close(fd);
    io_.run();
}

TEST_F(IstServiceTest, StartIstAbortsOnMissingVectorStorage)
{
    // Remove the vectors directory so collateral verification fails
    fs::remove_all(tmp_dir_ / "vectors");

    init_from_file(config_path_);

    ParamMap params;
    EXPECT_THROW(service_->start_ist(params), ist_err::ResourceNotFound);
    EXPECT_EQ(service_->state().status, IstStatus::aborted);
    EXPECT_EQ(service_->state().stage, IstStage::idle);
}

TEST_F(IstServiceTest, StartIstAbortsOnMissingItmBinary)
{
    fs::remove(tmp_dir_ / "vectors" / "kist_itm");

    init_from_file(config_path_);

    ParamMap params;
    EXPECT_THROW(service_->start_ist(params), ist_err::ResourceNotFound);
    EXPECT_EQ(service_->state().status, IstStatus::aborted);
    EXPECT_EQ(service_->state().stage, IstStage::idle);
}

TEST_F(IstServiceTest, StartIstFailsOnMissingVerificationKey)
{
    init_from_file(config_path_);
    fs::remove(tmp_dir_ / "verify_key.pem");

    ParamMap params;
    EXPECT_THROW(service_->start_ist(params), ist_err::InternalFailure);
    EXPECT_EQ(service_->state().status, IstStatus::failed);
    EXPECT_EQ(service_->state().stage, IstStage::idle);
}

TEST_F(IstServiceTest, StartIstAbortsOnMissingBinarySignature)
{
    fs::remove(tmp_dir_ / "vectors" / "kist_itm.sig");

    init_from_file(config_path_);

    ParamMap params;
    EXPECT_THROW(service_->start_ist(params), ist_err::ResourceNotFound);
    EXPECT_EQ(service_->state().status, IstStatus::aborted);
    EXPECT_EQ(service_->state().stage, IstStage::idle);
}

TEST_F(IstServiceTest, StartIstAbortsOnMissingGoldenRes)
{
    fs::remove_all(tmp_dir_ / "vectors" / "GOLDEN_RES");

    init_from_file(config_path_);

    ParamMap params;
    EXPECT_THROW(service_->start_ist(params), ist_err::ResourceNotFound);
    EXPECT_EQ(service_->state().status, IstStatus::aborted);
    EXPECT_EQ(service_->state().stage, IstStage::idle);
}

TEST_F(IstServiceTest, StartIstAbortsOnEmptyGoldenRes)
{
    fs::remove_all(tmp_dir_ / "vectors" / "GOLDEN_RES");
    fs::create_directories(tmp_dir_ / "vectors" / "GOLDEN_RES");

    init_from_file(config_path_);

    ParamMap params;
    EXPECT_THROW(service_->start_ist(params), ist_err::ResourceNotFound);
    EXPECT_EQ(service_->state().status, IstStatus::aborted);
    EXPECT_EQ(service_->state().stage, IstStage::idle);
}

TEST_F(IstServiceTest, StartIstAbortsOnUnknownParam)
{
    init_from_file(config_path_);

    ParamMap params;
    params["unknownParam"] = std::string("value");
    EXPECT_THROW(service_->start_ist(params), ist_err::InvalidArgument);
    EXPECT_EQ(service_->state().status, IstStatus::aborted);
}

TEST_F(IstServiceTest, StartIstAbortsOnOversizedParam)
{
    init_from_file(config_path_);

    ParamMap params;
    params["customTestList"] = std::string(5000, 'A'); // exceeds 4096 limit
    EXPECT_THROW(service_->start_ist(params), ist_err::InvalidArgument);
    EXPECT_EQ(service_->state().status, IstStatus::aborted);
}

TEST_F(IstServiceTest, StartIstCallsAssertHook)
{
    init_from_file(config_path_);

    // Expect the istBootAssert hook to be called
    std::move_only_function<void(bool) const> assert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { assert_done = std::move(done); });

    ParamMap params;
    start_ist(params);

    EXPECT_EQ(service_->state().status, IstStatus::in_progress);
    EXPECT_EQ(service_->state().stage, IstStage::pending_ist_boot);

    // Verify callback was captured
    ASSERT_TRUE(assert_done);
}

TEST_F(IstServiceTest, AssertHookFailureTransitionsToFailed)
{
    init_from_file(config_path_);

    std::move_only_function<void(bool) const> assert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { assert_done = std::move(done); });

    ParamMap params;
    start_ist(params);

    // Simulate hook failure
    assert_done(false);
    io_.run();
    io_.restart();

    EXPECT_EQ(service_->state().status, IstStatus::failed);
    EXPECT_EQ(service_->state().stage, IstStage::idle);
}

TEST_F(IstServiceTest, SetupFailureArchivesResults)
{
    init_from_file(config_path_);

    std::move_only_function<void(bool) const> assert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { assert_done = std::move(done); });

    // Boot mode was never asserted, so cleanup must not try to unwind it
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .Times(0);

    start_ist();
    assert_done(false);
    io_.run();
    io_.restart();

    EXPECT_EQ(service_->state().stage, IstStage::idle);
    EXPECT_TRUE(fs::exists(tmp_dir_ / "results" / "ist_results.tar.gz"));
}

TEST_F(IstServiceTest, AssertHookSuccessWaitsForPowerCycle)
{
    init_from_file(config_path_);

    std::move_only_function<void(bool) const> assert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { assert_done = std::move(done); });

    std::move_only_function<void(bool) const> power_done;
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([&](DoneCb done) { power_done = std::move(done); });

    ParamMap params;
    start_ist(params);

    // Simulate hook success → should start power cycle wait
    assert_done(true);

    EXPECT_EQ(service_->state().stage, IstStage::pending_power_cycle);
    ASSERT_TRUE(power_done);
}

TEST_F(IstServiceTest, PendingPowerCycleReSignalsStageAfterDelay)
{
    init_from_file(config_path_);

    std::move_only_function<void(bool) const> assert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { assert_done = std::move(done); });

    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([](DoneCb) {});

    ParamMap params;
    start_ist(params);

    EXPECT_CALL(*publisher_, re_signal_stage()).Times(1);

    assert_done(true);
    EXPECT_EQ(service_->state().stage, IstStage::pending_power_cycle);

    // Advance past the 2-second re-signal timer
    io_.run_for(std::chrono::seconds(3));
}

TEST_F(IstServiceTest, ReSignalTimerCancelledOnAssertFailure)
{
    init_from_file(config_path_);

    std::move_only_function<void(bool) const> assert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { assert_done = std::move(done); });

    ParamMap params;
    start_ist(params);

    EXPECT_CALL(*publisher_, re_signal_stage()).Times(0);

    assert_done(false);
    io_.run();
    io_.restart();
    EXPECT_EQ(service_->state().stage, IstStage::idle);

    io_.run_for(std::chrono::seconds(3));
}

TEST_F(IstServiceTest, PowerCycleFailureRunsDeassertThenFails)
{
    init_from_file(config_path_);

    std::move_only_function<void(bool) const> assert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { assert_done = std::move(done); });

    std::move_only_function<void(bool) const> power_done;
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([&](DoneCb done) { power_done = std::move(done); });

    std::move_only_function<void(bool) const> deassert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&, std::chrono::seconds) {
            deassert_done = std::move(done);
        });

    ParamMap params;
    start_ist(params);
    assert_done(true);

    // Simulate power cycle failure → should trigger cleanup/deassert
    power_done(false);
    io_.run();
    io_.restart();

    EXPECT_EQ(service_->state().stage, IstStage::cleanup);
    ASSERT_TRUE(deassert_done);

    deassert_done(true);
    io_.run();
    io_.restart();

    EXPECT_EQ(service_->state().status, IstStatus::failed);
    EXPECT_EQ(service_->state().stage, IstStage::idle);
}

TEST_F(IstServiceTest, PowerCycleSuccessStartsItm)
{
    init_from_file(config_path_);

    std::move_only_function<void(bool) const> assert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { assert_done = std::move(done); });

    std::move_only_function<void(bool) const> power_done;
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([&](DoneCb done) { power_done = std::move(done); });

    ItmDoneCb itm_done;
    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([&](const IstTestConfig&, const IstPlatformConfig&,
                      ItmDoneCb done,
                      ProgressCb) { itm_done = std::move(done); });

    ParamMap params;
    start_ist(params);
    assert_done(true);
    power_done(true);

    EXPECT_EQ(service_->state().stage, IstStage::running_ist);
    ASSERT_TRUE(itm_done);
}

TEST_F(IstServiceTest, CakBypassScriptRunsWhenPresent)
{
    std::ofstream give_me_a_name(tmp_dir_ / "hooks" / "ist_cak_bypass.sh");
    init_from_file(config_path_);

    std::move_only_function<void(bool) const> assert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { assert_done = std::move(done); });

    std::move_only_function<void(bool) const> power_done;
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([&](DoneCb done) { power_done = std::move(done); });

    std::move_only_function<void(bool) const> cak_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("CAK bypass"), ::testing::_,
                          ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { cak_done = std::move(done); });

    ItmDoneCb itm_done;
    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([&](const IstTestConfig&, const IstPlatformConfig&,
                      ItmDoneCb done,
                      ProgressCb) { itm_done = std::move(done); });

    ParamMap params;
    start_ist(params);
    assert_done(true);
    power_done(true);

    ASSERT_TRUE(cak_done);
    EXPECT_FALSE(itm_done);

    cak_done(true);

    EXPECT_EQ(service_->state().stage, IstStage::running_ist);
    ASSERT_TRUE(itm_done);
}

TEST_F(IstServiceTest, CakBypassFailureAbortsIst)
{
    std::ofstream give_me_a_name(tmp_dir_ / "hooks" / "ist_cak_bypass.sh");
    init_from_file(config_path_);

    std::move_only_function<void(bool) const> assert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { assert_done = std::move(done); });

    std::move_only_function<void(bool) const> power_done;
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([&](DoneCb done) { power_done = std::move(done); });

    std::move_only_function<void(bool) const> cak_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("CAK bypass"), ::testing::_,
                          ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { cak_done = std::move(done); });

    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .Times(0);

    std::move_only_function<void(bool) const> deassert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&, std::chrono::seconds) {
            deassert_done = std::move(done);
        });

    ParamMap params;
    start_ist(params);
    assert_done(true);
    power_done(true);
    ASSERT_TRUE(cak_done);

    cak_done(false);
    io_.run();
    io_.restart();

    EXPECT_EQ(service_->state().stage, IstStage::cleanup);
    ASSERT_TRUE(deassert_done);

    deassert_done(true);
    io_.run();
    io_.restart();

    EXPECT_EQ(service_->state().status, IstStatus::failed);
    EXPECT_EQ(service_->state().stage, IstStage::idle);
}

TEST_F(IstServiceTest, CakBypassSkippedWhenScriptMissing)
{
    init_from_file(config_path_);

    std::move_only_function<void(bool) const> assert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { assert_done = std::move(done); });

    std::move_only_function<void(bool) const> power_done;
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([&](DoneCb done) { power_done = std::move(done); });

    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("CAK bypass"), ::testing::_,
                          ::testing::_, ::testing::_))
        .Times(0);

    ItmDoneCb itm_done;
    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([&](const IstTestConfig&, const IstPlatformConfig&,
                      ItmDoneCb done,
                      ProgressCb) { itm_done = std::move(done); });

    ParamMap params;
    start_ist(params);
    assert_done(true);
    power_done(true);

    EXPECT_EQ(service_->state().stage, IstStage::running_ist);
    ASSERT_TRUE(itm_done);
}

TEST_F(IstServiceTest, AutoRebootPassesSkipCakToResetHook)
{
    init_from_file(config_path_);

    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([](const std::string&, const std::string&, DoneCb done,
                     const std::vector<std::string>&,
                     std::chrono::seconds) { done(true); });
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([](DoneCb done) { done(true); });
    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([](const IstTestConfig&, const IstPlatformConfig&,
                     ItmDoneCb done, ProgressCb) { done(0); });
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([](const std::string&, const std::string&, DoneCb done,
                     const std::vector<std::string>&,
                     std::chrono::seconds) { done(true); });

    std::vector<std::string> captured_args;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("resetSystem hook"), ::testing::_,
                          ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      std::vector<std::string> args, std::chrono::seconds) {
            captured_args = std::move(args);
            done(true);
        });

    ParamMap params;
    params["autoRebootOnComplete"] = true;
    start_ist(params);
    io_.run();
    io_.restart();

    ASSERT_THAT(captured_args,
                ::testing::ElementsAre(std::string("--skip-cak")));
    EXPECT_EQ(service_->state().status, IstStatus::completed);
}

TEST_F(IstServiceTest, ItmSuccessCompletesWithCleanup)
{
    init_from_file(config_path_);

    // Chain: assert hook → power cycle → ITM → deassert hook
    std::move_only_function<void(bool) const> assert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { assert_done = std::move(done); });

    std::move_only_function<void(bool) const> power_done;
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([&](DoneCb done) { power_done = std::move(done); });

    ItmDoneCb itm_done;
    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([&](const IstTestConfig&, const IstPlatformConfig&,
                      ItmDoneCb done,
                      ProgressCb) { itm_done = std::move(done); });

    std::move_only_function<void(bool) const> deassert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&, std::chrono::seconds) {
            deassert_done = std::move(done);
        });

    ParamMap params;
    start_ist(params);
    assert_done(true);
    power_done(true);
    itm_done(0); // ITM succeeded
    io_.run();
    io_.restart();

    EXPECT_EQ(service_->state().stage, IstStage::cleanup);

    deassert_done(true); // Deassert succeeded
    io_.run();
    io_.restart();

    EXPECT_EQ(service_->state().status, IstStatus::completed);
    EXPECT_EQ(service_->state().stage, IstStage::idle);
}

TEST_F(IstServiceTest, ItmFailureResultsInFailedStatus)
{
    init_from_file(config_path_);

    std::move_only_function<void(bool) const> assert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { assert_done = std::move(done); });

    std::move_only_function<void(bool) const> power_done;
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([&](DoneCb done) { power_done = std::move(done); });

    ItmDoneCb itm_done;
    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([&](const IstTestConfig&, const IstPlatformConfig&,
                      ItmDoneCb done,
                      ProgressCb) { itm_done = std::move(done); });

    std::move_only_function<void(bool) const> deassert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&, std::chrono::seconds) {
            deassert_done = std::move(done);
        });

    ParamMap params;
    start_ist(params);
    assert_done(true);
    power_done(true);
    itm_done(1); // ITM failed (infra error)
    io_.run();
    io_.restart();

    EXPECT_EQ(service_->state().stage, IstStage::cleanup);

    deassert_done(true);
    io_.run();
    io_.restart();

    EXPECT_EQ(service_->state().status, IstStatus::failed);
    EXPECT_EQ(service_->state().stage, IstStage::idle);
}

TEST_F(IstServiceTest, CleanupDeassertFailureStaysInFailed)
{
    init_from_file(config_path_);

    std::move_only_function<void(bool) const> assert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { assert_done = std::move(done); });

    std::move_only_function<void(bool) const> power_done;
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([&](DoneCb done) { power_done = std::move(done); });

    ItmDoneCb itm_done;
    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([&](const IstTestConfig&, const IstPlatformConfig&,
                      ItmDoneCb done,
                      ProgressCb) { itm_done = std::move(done); });

    std::move_only_function<void(bool) const> deassert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&, std::chrono::seconds) {
            deassert_done = std::move(done);
        });

    ParamMap params;
    start_ist(params);
    assert_done(true);
    power_done(true);
    itm_done(0);
    io_.run();
    io_.restart();

    // Deassert hook fails
    deassert_done(false);
    io_.run();
    io_.restart();

    EXPECT_EQ(service_->state().status, IstStatus::failed);
    EXPECT_EQ(service_->state().stage, IstStage::idle);
}

TEST_F(IstServiceTest, AutoRebootCallsResetHook)
{
    init_from_file(config_path_);

    std::move_only_function<void(bool) const> assert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { assert_done = std::move(done); });

    std::move_only_function<void(bool) const> power_done;
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([&](DoneCb done) { power_done = std::move(done); });

    ItmDoneCb itm_done;
    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([&](const IstTestConfig&, const IstPlatformConfig&,
                      ItmDoneCb done,
                      ProgressCb) { itm_done = std::move(done); });

    std::move_only_function<void(bool) const> deassert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&, std::chrono::seconds) {
            deassert_done = std::move(done);
        });

    std::move_only_function<void(bool) const> reset_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("resetSystem hook"), ::testing::_,
                          ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { reset_done = std::move(done); });

    // Enable auto-reboot
    ParamMap params;
    params["autoRebootOnComplete"] = true;
    start_ist(params);
    assert_done(true);
    power_done(true);
    itm_done(0);
    io_.run();
    io_.restart();
    deassert_done(true);
    io_.run();
    io_.restart();

    // Reset hook should have been called
    ASSERT_TRUE(reset_done);

    reset_done(true);

    EXPECT_EQ(service_->state().status, IstStatus::completed);
    EXPECT_EQ(service_->state().stage, IstStage::idle);
}

TEST_F(IstServiceTest, StartIstPassesTestParams)
{
    init_from_file(config_path_);

    IstTestConfig captured_cfg;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([](const std::string&, const std::string&, DoneCb done,
                     const std::vector<std::string>&,
                     std::chrono::seconds) { done(true); });

    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([](DoneCb done) { done(true); });

    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([&](const IstTestConfig& cfg, const IstPlatformConfig&,
                      ItmDoneCb done, ProgressCb) {
            captured_cfg = cfg;
            done(0);
        });

    // Deassert hook in cleanup
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([](const std::string&, const std::string&, DoneCb done,
                     const std::vector<std::string>&,
                     std::chrono::seconds) { done(true); });

    ParamMap params;
    params["customTestList"] = std::string("test1,test2");
    params["customSocketList"] = std::string("0,1");
    params["istContinueOnFail"] = true;
    params["istSaveResOnPass"] = true;
    params["istSaveResOnFail"] = false;
    params["istSwTimeoutSec"] = 600;
    params["autoRebootOnComplete"] = false;
    start_ist(params);
    io_.run();
    io_.restart();

    ASSERT_TRUE(captured_cfg.custom_test_list.has_value());
    EXPECT_EQ(*captured_cfg.custom_test_list, "test1,test2");
    ASSERT_TRUE(captured_cfg.custom_socket_list.has_value());
    EXPECT_EQ(*captured_cfg.custom_socket_list, "0,1");
    ASSERT_TRUE(captured_cfg.continue_on_fail.has_value());
    EXPECT_TRUE(*captured_cfg.continue_on_fail);
    ASSERT_TRUE(captured_cfg.save_res_on_pass.has_value());
    EXPECT_TRUE(*captured_cfg.save_res_on_pass);
    ASSERT_TRUE(captured_cfg.save_res_on_fail.has_value());
    EXPECT_FALSE(*captured_cfg.save_res_on_fail);
    ASSERT_TRUE(captured_cfg.sw_timeout_sec.has_value());
    EXPECT_EQ(*captured_cfg.sw_timeout_sec, 600);
    EXPECT_FALSE(captured_cfg.auto_reboot_on_complete);
}

TEST_F(IstServiceTest, SwTimeoutClampedToRange)
{
    init_from_file(config_path_);

    IstTestConfig captured_cfg;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([](const std::string&, const std::string&, DoneCb done,
                     const std::vector<std::string>&,
                     std::chrono::seconds) { done(true); });
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([](DoneCb done) { done(true); });
    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([&](const IstTestConfig& cfg, const IstPlatformConfig&,
                      ItmDoneCb done, ProgressCb) {
            captured_cfg = cfg;
            done(0);
        });
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([](const std::string&, const std::string&, DoneCb done,
                     const std::vector<std::string>&,
                     std::chrono::seconds) { done(true); });

    // Pass a timeout below minimum (60s)
    ParamMap params;
    params["istSwTimeoutSec"] = 5;
    start_ist(params);
    io_.run();
    io_.restart();

    ASSERT_TRUE(captured_cfg.sw_timeout_sec.has_value());
    EXPECT_EQ(*captured_cfg.sw_timeout_sec, 60); // clamped to min
}

TEST_F(IstServiceTest, InitializeRejectsNonexistentHookDir)
{
    write_config(R"({
        "hookDirectory": "/nonexistent/path/hooks",
        "hookPaths": {},
        "storageConfig": {}
    })");
    EXPECT_FALSE(init_from_file(config_path_));
}

TEST_F(IstServiceTest, InitializeRejectsHookDirOutsideTrustedRoot)
{
    fs::path outside = fs::temp_directory_path() /
                       ("ist_untrusted_" + std::to_string(::getpid()));
    fs::create_directories(outside / "hooks");
    std::ofstream hook_stub(outside / "hooks" / "deassert.sh");

    write_config(R"({
        "hookDirectory": ")" +
                 (outside / "hooks").string() + R"(",
        "hookPaths": {
            "istBootDeassert": ")" +
                 (outside / "hooks/deassert.sh").string() + R"("
        },
        "storageConfig": {},
        "softwareInventoryId": "IST_Vectors"
    })");
    EXPECT_FALSE(init_from_file(config_path_));

    fs::remove_all(outside);
}

TEST_F(IstServiceTest, InitializeRejectsEmptyHookPath)
{
    write_config(R"({
        "hookDirectory": ")" +
                 (tmp_dir_ / "hooks").string() + R"(",
        "hookPaths": {
            "istBootAssert": ""
        },
        "storageConfig": {},
        "softwareInventoryId": "IST_Vectors"
    })");
    EXPECT_FALSE(init_from_file(config_path_));
}

TEST_F(IstServiceTest, StartIstThrowsWhenAssertHookMissing)
{
    // Config without istBootAssert hook
    write_config(R"({
        "hookDirectory": ")" +
                 (tmp_dir_ / "hooks").string() + R"(",
        "hookPaths": {
            "istBootDeassert": ")" +
                 (tmp_dir_ / "hooks/deassert.sh").string() + R"("
        },
        "storageConfig": {
            "vectorMountPath": ")" +
                 (tmp_dir_ / "vectors").string() + R"(",
            "vectorStoragePath": ")" +
                 (tmp_dir_ / "storage").string() + R"(",
            "resultStoragePath": ")" +
                 (tmp_dir_ / "results").string() + R"("
        },
        "softwareInventoryId": "IST_Vectors"
    })");
    init_from_file(config_path_);

    ParamMap params;
    EXPECT_THROW(service_->start_ist(params), ist_err::InternalFailure);
    EXPECT_EQ(service_->state().status, IstStatus::failed);
    EXPECT_EQ(service_->state().stage, IstStage::idle);
}

TEST_F(IstServiceTest, SwTimeoutClampedToMax)
{
    init_from_file(config_path_);

    IstTestConfig captured_cfg;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([](const std::string&, const std::string&, DoneCb done,
                     const std::vector<std::string>&,
                     std::chrono::seconds) { done(true); });
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([](DoneCb done) { done(true); });
    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([&](const IstTestConfig& cfg, const IstPlatformConfig&,
                      ItmDoneCb done, ProgressCb) {
            captured_cfg = cfg;
            done(0);
        });
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([](const std::string&, const std::string&, DoneCb done,
                     const std::vector<std::string>&,
                     std::chrono::seconds) { done(true); });

    ParamMap params;
    params["istSwTimeoutSec"] = 99999;
    start_ist(params);
    io_.run();
    io_.restart();

    ASSERT_TRUE(captured_cfg.sw_timeout_sec.has_value());
    EXPECT_EQ(*captured_cfg.sw_timeout_sec, 7200); // clamped to max
}

TEST_F(IstServiceTest, AutoRebootResetFailureTransitionsToFailed)
{
    init_from_file(config_path_);

    std::move_only_function<void(bool) const> assert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { assert_done = std::move(done); });

    std::move_only_function<void(bool) const> power_done;
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([&](DoneCb done) { power_done = std::move(done); });

    ItmDoneCb itm_done;
    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([&](const IstTestConfig&, const IstPlatformConfig&,
                      ItmDoneCb done,
                      ProgressCb) { itm_done = std::move(done); });

    std::move_only_function<void(bool) const> deassert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&, std::chrono::seconds) {
            deassert_done = std::move(done);
        });

    std::move_only_function<void(bool) const> reset_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("resetSystem hook"), ::testing::_,
                          ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { reset_done = std::move(done); });

    ParamMap params;
    params["autoRebootOnComplete"] = true;
    start_ist(params);
    assert_done(true);
    power_done(true);
    itm_done(0);
    io_.run();
    io_.restart();
    deassert_done(true);
    io_.run();
    io_.restart();

    // Reset hook fails
    reset_done(false);

    EXPECT_EQ(service_->state().status, IstStatus::failed);
    EXPECT_EQ(service_->state().stage, IstStage::idle);
}

TEST_F(IstServiceTest, AutoRebootWithItmFailureStillFailed)
{
    init_from_file(config_path_);

    std::move_only_function<void(bool) const> assert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { assert_done = std::move(done); });

    std::move_only_function<void(bool) const> power_done;
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([&](DoneCb done) { power_done = std::move(done); });

    ItmDoneCb itm_done;
    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([&](const IstTestConfig&, const IstPlatformConfig&,
                      ItmDoneCb done,
                      ProgressCb) { itm_done = std::move(done); });

    std::move_only_function<void(bool) const> deassert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&, std::chrono::seconds) {
            deassert_done = std::move(done);
        });

    std::move_only_function<void(bool) const> reset_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("resetSystem hook"), ::testing::_,
                          ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { reset_done = std::move(done); });

    ParamMap params;
    params["autoRebootOnComplete"] = true;
    start_ist(params);
    assert_done(true);
    power_done(true);
    itm_done(1); // ITM failed (infra error)
    io_.run();
    io_.restart();

    deassert_done(true);
    io_.run();
    io_.restart();

    // Reset succeeds but ITM had failed
    reset_done(true);

    EXPECT_EQ(service_->state().status, IstStatus::failed);
    EXPECT_EQ(service_->state().stage, IstStage::idle);
}

TEST_F(IstServiceTest, AutoRebootFailsWhenResetHookMissing)
{
    // Config without resetSystem hook
    write_config(R"({
        "hookDirectory": ")" +
                 (tmp_dir_ / "hooks").string() + R"(",
        "hookPaths": {
            "istBootAssert": ")" +
                 (tmp_dir_ / "hooks/assert.sh").string() + R"(",
            "istBootDeassert": ")" +
                 (tmp_dir_ / "hooks/deassert.sh").string() + R"("
        },
        "storageConfig": {
            "vectorMountPath": ")" +
                 (tmp_dir_ / "vectors").string() + R"(",
            "vectorStoragePath": ")" +
                 (tmp_dir_ / "storage").string() + R"(",
            "resultStoragePath": ")" +
                 (tmp_dir_ / "results").string() + R"("
        },
        "softwareInventoryId": "IST_Vectors"
    })");
    init_from_file(config_path_);

    std::move_only_function<void(bool) const> assert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { assert_done = std::move(done); });

    std::move_only_function<void(bool) const> power_done;
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([&](DoneCb done) { power_done = std::move(done); });

    ItmDoneCb itm_done;
    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([&](const IstTestConfig&, const IstPlatformConfig&,
                      ItmDoneCb done,
                      ProgressCb) { itm_done = std::move(done); });

    std::move_only_function<void(bool) const> deassert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&, std::chrono::seconds) {
            deassert_done = std::move(done);
        });

    ParamMap params;
    params["autoRebootOnComplete"] = true;
    start_ist(params);
    assert_done(true);
    power_done(true);
    itm_done(0);
    io_.run();
    io_.restart();
    deassert_done(true);
    io_.run();
    io_.restart();

    // resetSystem hook is missing -> should fail in cleanup
    EXPECT_EQ(service_->state().status, IstStatus::failed);
    EXPECT_EQ(service_->state().stage, IstStage::idle);
}

TEST_F(IstServiceTest, StartIstAbortsOnMissingResultStorageConfig)
{
    // Config without resultStoragePath
    write_config(R"({
        "hookDirectory": ")" +
                 (tmp_dir_ / "hooks").string() + R"(",
        "hookPaths": {
            "istBootAssert": ")" +
                 (tmp_dir_ / "hooks/assert.sh").string() + R"(",
            "istBootDeassert": ")" +
                 (tmp_dir_ / "hooks/deassert.sh").string() + R"("
        },
        "storageConfig": {
            "vectorMountPath": ")" +
                 (tmp_dir_ / "vectors").string() + R"("
        },
        "softwareInventoryId": "IST_Vectors"
    })");
    init_from_file(config_path_);

    ParamMap params;
    EXPECT_THROW(service_->start_ist(params), ist_err::InternalFailure);
    EXPECT_EQ(service_->state().status, IstStatus::aborted);
}

TEST_F(IstServiceTest, EachRunGetsUniqueObjectPath)
{
    init_from_file(config_path_);

    // --- First run ---
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([](const std::string&, const std::string&, DoneCb done,
                     const std::vector<std::string>&,
                     std::chrono::seconds) { done(true); });
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([](DoneCb done) { done(true); });
    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([](const IstTestConfig&, const IstPlatformConfig&,
                     ItmDoneCb done, ProgressCb) { done(0); });
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([](const std::string&, const std::string&, DoneCb done,
                     const std::vector<std::string>&,
                     std::chrono::seconds) { done(true); });

    ParamMap params1;
    std::string path1 = start_ist(params1);
    io_.run();
    io_.restart();

    // --- Second run ---
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([](const std::string&, const std::string&, DoneCb done,
                     const std::vector<std::string>&,
                     std::chrono::seconds) { done(true); });
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([](DoneCb done) { done(true); });
    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([](const IstTestConfig&, const IstPlatformConfig&,
                     ItmDoneCb done, ProgressCb) { done(0); });
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([](const std::string&, const std::string&, DoneCb done,
                     const std::vector<std::string>&,
                     std::chrono::seconds) { done(true); });

    ParamMap params2;
    std::string path2 = start_ist(params2);
    io_.run();
    io_.restart();

    EXPECT_NE(path1, path2);
    EXPECT_EQ(path1, "/com/nvidia/vera/ist/runs/0");
    EXPECT_EQ(path2, "/com/nvidia/vera/ist/runs/1");
}

TEST_F(IstServiceTest, SecondRunAfterCompletionWorks)
{
    init_from_file(config_path_);

    // --- First run: full success ---
    std::move_only_function<void(bool) const> assert_done1;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&, std::chrono::seconds) {
            assert_done1 = std::move(done);
        });

    std::move_only_function<void(bool) const> power_done1;
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([&](DoneCb done) { power_done1 = std::move(done); });

    ItmDoneCb itm_done1;
    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([&](const IstTestConfig&, const IstPlatformConfig&,
                      ItmDoneCb done,
                      ProgressCb) { itm_done1 = std::move(done); });

    std::move_only_function<void(bool) const> deassert_done1;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&, std::chrono::seconds) {
            deassert_done1 = std::move(done);
        });

    ParamMap params1;
    params1["customTestList"] = std::string("testA");
    start_ist(params1);
    assert_done1(true);
    power_done1(true);
    itm_done1(0);
    io_.run();
    io_.restart();
    deassert_done1(true);
    io_.run();
    io_.restart();

    EXPECT_EQ(service_->state().status, IstStatus::completed);
    EXPECT_EQ(service_->state().stage, IstStage::idle);

    // --- Second run: should start cleanly with fresh state ---
    std::move_only_function<void(bool) const> assert_done2;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&, std::chrono::seconds) {
            assert_done2 = std::move(done);
        });

    std::move_only_function<void(bool) const> power_done2;
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([&](DoneCb done) { power_done2 = std::move(done); });

    ItmDoneCb itm_done2;
    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([&](const IstTestConfig& cfg, const IstPlatformConfig&,
                      ItmDoneCb done, ProgressCb) {
            // Verify old params are NOT carried over
            EXPECT_FALSE(cfg.custom_test_list.has_value() &&
                         *cfg.custom_test_list == "testA");
            itm_done2 = std::move(done);
        });

    std::move_only_function<void(bool) const> deassert_done2;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&, std::chrono::seconds) {
            deassert_done2 = std::move(done);
        });

    ParamMap params2; // no customTestList this time
    EXPECT_NO_THROW(start_ist(params2));
    EXPECT_EQ(service_->state().progress, 0);
    EXPECT_EQ(service_->state().status, IstStatus::in_progress);

    assert_done2(true);
    power_done2(true);
    itm_done2(0);
    io_.run();
    io_.restart();
    deassert_done2(true);
    io_.run();
    io_.restart();

    EXPECT_EQ(service_->state().status, IstStatus::completed);
    EXPECT_EQ(service_->state().stage, IstStage::idle);
}

TEST_F(IstServiceTest, RunObjectCreatedWithCorrectPath)
{
    init_from_file(config_path_);

    EXPECT_CALL(
        *publisher_,
        create_run_object(StrEq("/com/nvidia/vera/ist/runs/0"), ::testing::_))
        .Times(1);

    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([](const std::string&, const std::string&, DoneCb done,
                     const std::vector<std::string>&,
                     std::chrono::seconds) { done(true); });
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([](DoneCb done) { done(true); });
    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([](const IstTestConfig&, const IstPlatformConfig&,
                     ItmDoneCb done, ProgressCb) { done(0); });
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([](const std::string&, const std::string&, DoneCb done,
                     const std::vector<std::string>&,
                     std::chrono::seconds) { done(true); });

    ParamMap params;
    std::string path = start_ist(params);
    io_.run();
    io_.restart();

    EXPECT_EQ(path, "/com/nvidia/vera/ist/runs/0");
    EXPECT_EQ(service_->current_run_path(), path);
    EXPECT_EQ(service_->state().status, IstStatus::completed);
}

TEST_F(IstServiceTest, RunObjectNotCreatedOnCollateralAbort)
{
    fs::remove_all(tmp_dir_ / "vectors");
    init_from_file(config_path_);

    EXPECT_CALL(*publisher_, create_run_object(::testing::_, ::testing::_))
        .Times(0);

    ParamMap params;
    EXPECT_THROW(service_->start_ist(params), ist_err::ResourceNotFound);
    EXPECT_EQ(service_->state().status, IstStatus::aborted);
}

TEST_F(IstServiceTest, RunObjectCreatedOnFailure)
{
    init_from_file(config_path_);

    EXPECT_CALL(
        *publisher_,
        create_run_object(StrEq("/com/nvidia/vera/ist/runs/0"), ::testing::_))
        .Times(1);

    DoneCb assert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { assert_done = std::move(done); });

    ParamMap params;
    start_ist(params);
    assert_done(false);
    io_.run();
    io_.restart();

    EXPECT_EQ(service_->state().status, IstStatus::failed);
}

TEST_F(IstServiceTest, RunCounterIncrementsAfterFailure)
{
    init_from_file(config_path_);

    // First run: fails at assert hook
    DoneCb assert_done1;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&, std::chrono::seconds) {
            assert_done1 = std::move(done);
        });

    ParamMap params1;
    std::string path1 = start_ist(params1);
    assert_done1(false);
    io_.run();
    io_.restart();
    EXPECT_EQ(path1, "/com/nvidia/vera/ist/runs/0");

    // Second run: counter should still be 1, not reset
    DoneCb assert_done2;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&, std::chrono::seconds) {
            assert_done2 = std::move(done);
        });

    ParamMap params2;
    std::string path2 = start_ist(params2);
    EXPECT_EQ(path2, "/com/nvidia/vera/ist/runs/1");
}

TEST_F(IstServiceTest, ProgressCallbackUpdatesStateAndPublishes)
{
    init_from_file(config_path_);

    DoneCb assert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { assert_done = std::move(done); });

    DoneCb power_done;
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([&](DoneCb done) { power_done = std::move(done); });

    ItmDoneCb itm_done;
    ProgressCb progress_cb;
    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([&](const IstTestConfig&, const IstPlatformConfig&,
                      ItmDoneCb done, ProgressCb on_progress) {
            itm_done = std::move(done);
            progress_cb = std::move(on_progress);
        });

    ParamMap params;
    start_ist(params);
    assert_done(true);
    power_done(true);

    ASSERT_TRUE(progress_cb);

    EXPECT_CALL(*publisher_, publish_progress(42)).Times(1);
    progress_cb(42);
    EXPECT_EQ(service_->state().progress, 42);

    EXPECT_CALL(*publisher_, publish_progress(99)).Times(1);
    progress_cb(99);
    EXPECT_EQ(service_->state().progress, 99);
}

TEST_F(IstServiceTest, ParamTypeMismatchRejected)
{
    init_from_file(config_path_);

    ParamMap params;
    params["istSwTimeoutSec"] = std::string("not_a_number");
    EXPECT_THROW(service_->start_ist(params), ist_err::InvalidArgument);
    EXPECT_EQ(service_->state().status, IstStatus::aborted);
}

TEST_F(IstServiceTest, SecondRunAfterFailureWorks)
{
    init_from_file(config_path_);

    // --- First run: fails at assert hook ---
    DoneCb assert_done1;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&, std::chrono::seconds) {
            assert_done1 = std::move(done);
        });

    ParamMap params1;
    start_ist(params1);
    assert_done1(false);
    io_.run();
    io_.restart();

    EXPECT_EQ(service_->state().status, IstStatus::failed);
    EXPECT_EQ(service_->state().stage, IstStage::idle);

    // --- Second run: should be accepted and start cleanly ---
    DoneCb assert_done2;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&, std::chrono::seconds) {
            assert_done2 = std::move(done);
        });

    DoneCb power_done2;
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([&](DoneCb done) { power_done2 = std::move(done); });

    ItmDoneCb itm_done2;
    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([&](const IstTestConfig&, const IstPlatformConfig&,
                      ItmDoneCb done,
                      ProgressCb) { itm_done2 = std::move(done); });

    DoneCb deassert_done2;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&, std::chrono::seconds) {
            deassert_done2 = std::move(done);
        });

    ParamMap params2;
    EXPECT_NO_THROW(start_ist(params2));
    EXPECT_EQ(service_->state().status, IstStatus::in_progress);
    EXPECT_EQ(service_->state().progress, 0);

    assert_done2(true);
    power_done2(true);
    itm_done2(0);
    io_.run();
    io_.restart();
    deassert_done2(true);
    io_.run();
    io_.restart();

    EXPECT_EQ(service_->state().status, IstStatus::completed);
    EXPECT_EQ(service_->state().stage, IstStage::idle);
}

TEST_F(IstServiceTest, StartIstUninitializedThrowsResourceNotFound)
{
    ParamMap params;
    EXPECT_THROW(service_->start_ist(params), ist_err::ResourceNotFound);
    EXPECT_EQ(service_->state().status, IstStatus::aborted);
    EXPECT_EQ(service_->state().stage, IstStage::idle);
}

// ----------------
// PLDM test helpers
// ----------------

namespace
{

uint32_t test_crc32(const uint8_t* data, size_t len)
{
    uint32_t crc = 0xFFFFFFFF;
    for (size_t i = 0; i < len; i++)
    {
        crc ^= data[i];
        for (int j = 0; j < 8; j++)
        {
            crc = (crc >> 1) ^ (0xEDB88320 & -(crc & 1));
        }
    }
    return ~crc;
}

void write_u16_le(uint8_t* p, uint16_t v)
{
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
}

void write_u32_le(uint8_t* p, uint32_t v)
{
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
}

static constexpr std::array<uint8_t, 16> k_ist_vectors_component_uuid = {
    0x8f, 0x1b, 0x9b, 0x0e, 0x3c, 0x6d, 0x4a, 0x8c,
    0x9f, 0x32, 0x12, 0xe7, 0xb4, 0xd9, 0xc5, 0xa1,
};

static constexpr std::array<uint8_t, 16> k_test_pldm_package_id = {
    0x7b, 0x29, 0x1c, 0x99, 0x6d, 0xb6, 0x42, 0x08,
    0x80, 0x1b, 0x02, 0x02, 0x6e, 0x46, 0x3c, 0x78,
};

void write_ist_vectors_component_descriptor(std::vector<uint8_t>& hdr,
                                            size_t offset)
{
    hdr[offset + 0] = 0x02;
    hdr[offset + 1] = 0x00;
    hdr[offset + 2] = 0x10;
    hdr[offset + 3] = 0x00;
    std::memcpy(hdr.data() + offset + 4, k_ist_vectors_component_uuid.data(),
                k_ist_vectors_component_uuid.size());
}

// Build a minimal PLDM firmware package (revision 4) wrapping `payload`.
// PackageHeaderIdentifier at offset 0, component UUID descriptor embedded
// before the header CRC trailer.
std::vector<uint8_t> build_pldm_package(const std::vector<uint8_t>& payload)
{
    constexpr uint16_t header_size = 64;
    constexpr uint8_t revision = 4;

    std::vector<uint8_t> hdr(header_size, 0);
    std::memcpy(hdr.data(), k_test_pldm_package_id.data(),
                k_test_pldm_package_id.size());
    hdr[16] = revision;
    write_u16_le(&hdr[17], header_size);
    write_ist_vectors_component_descriptor(hdr, 36);

    uint32_t payload_crc = test_crc32(payload.data(), payload.size());
    write_u32_le(&hdr[header_size - 4], payload_crc);

    uint32_t header_crc = test_crc32(hdr.data(), header_size - 8);
    write_u32_le(&hdr[header_size - 8], header_crc);

    std::vector<uint8_t> package;
    package.reserve(hdr.size() + payload.size());
    package.insert(package.end(), hdr.begin(), hdr.end());
    package.insert(package.end(), payload.begin(), payload.end());
    return package;
}

std::vector<uint8_t>
    build_pldm_package_with_component_info(const std::vector<uint8_t>& payload)
{
    constexpr uint16_t header_size = 106;
    constexpr uint8_t revision = 4;
    constexpr size_t device_record_offset = 37;
    constexpr uint16_t device_record_length = 32;
    constexpr size_t component_info_offset = 72;

    std::vector<uint8_t> hdr(header_size, 0);
    std::memcpy(hdr.data(), k_test_pldm_package_id.data(),
                k_test_pldm_package_id.size());
    hdr[16] = revision;
    write_u16_le(&hdr[17], header_size);
    write_u16_le(&hdr[32], 8); // ComponentBitmapBitLength
    hdr[35] = 0;               // PackageVersionStringLength
    hdr[36] = 1;               // DeviceIDRecordCount

    write_u16_le(&hdr[device_record_offset], device_record_length);
    hdr[device_record_offset + 2] = 1;  // DescriptorCount
    hdr[device_record_offset + 11] = 1; // ApplicableComponents
    write_ist_vectors_component_descriptor(hdr, device_record_offset + 12);

    hdr[69] = 0;               // DownstreamDeviceIDRecordCount
    write_u16_le(&hdr[70], 1); // ComponentImageCount
    write_u32_le(&hdr[component_info_offset + 12], header_size);
    write_u32_le(&hdr[component_info_offset + 16],
                 static_cast<uint32_t>(payload.size()));

    uint32_t payload_crc = test_crc32(payload.data(), payload.size());
    write_u32_le(&hdr[header_size - 4], payload_crc);

    uint32_t header_crc = test_crc32(hdr.data(), header_size - 8);
    write_u32_le(&hdr[header_size - 8], header_crc);

    std::vector<uint8_t> package;
    package.reserve(hdr.size() + payload.size());
    package.insert(package.end(), hdr.begin(), hdr.end());
    package.insert(package.end(), payload.begin(), payload.end());
    return package;
}

} // namespace

// ----------------
// StartUpdate / image transfer tests
// ----------------

TEST_F(IstServiceTest, StartUpdateReturnsSoftwareObjectPath)
{
    init_from_file(config_path_);
    std::string object_path;
    int fd = begin_start_update(&object_path);
    EXPECT_EQ(object_path,
              "/xyz/openbmc_project/inventory_software/IST_Vectors");
    ::close(fd);
    io_.run();
}

TEST_F(IstServiceTest, StartUpdateTransfersData)
{
    init_from_file(config_path_);
    int fd = begin_start_update();

    const std::string raw_payload = "hello image data";
    std::vector<uint8_t> payload(raw_payload.begin(), raw_payload.end());
    auto pldm_pkg = build_pldm_package(payload);
    ASSERT_EQ(::write(fd, pldm_pkg.data(), pldm_pkg.size()),
              static_cast<ssize_t>(pldm_pkg.size()));
    ::close(fd);

    io_.run();

    fs::path image_path = tmp_dir_ / "storage" / "CPU-IST.img";
    ASSERT_TRUE(fs::exists(image_path));

    std::ifstream img(image_path, std::ios::binary);
    std::string content((std::istreambuf_iterator<char>(img)),
                        std::istreambuf_iterator<char>());
    EXPECT_EQ(content, raw_payload);
}

TEST_F(IstServiceTest, StartUpdateRejectsConcurrentTransfer)
{
    init_from_file(config_path_);
    int fd = begin_start_update();

    auto [readFd2, writeFd2] = make_upload_socket_pair();
    EXPECT_THROW(service_->start_update(readFd2, k_apply_time_immediate),
                 ist_err::Unavailable);
    ::close(writeFd2);

    ::close(fd);
    io_.run();
}

TEST_F(IstServiceTest, StartUpdateRejectsWhileIstRunning)
{
    init_from_file(config_path_);

    DoneCb assert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { assert_done = std::move(done); });

    ParamMap params;
    start_ist(params);

    auto [readFd, writeFd] = make_upload_socket_pair();
    EXPECT_THROW(service_->start_update(readFd, k_apply_time_immediate),
                 ist_err::Unavailable);
    ::close(writeFd);
}

TEST_F(IstServiceTest, StartUpdateEmptyTransferCleansUp)
{
    init_from_file(config_path_);
    int fd = begin_start_update();
    ::close(fd);

    io_.run();

    fs::path image_path = tmp_dir_ / "storage" / "CPU-IST.img";
    EXPECT_FALSE(fs::exists(image_path));
}

TEST_F(IstServiceTest, StartUpdateTimesOut)
{
    IstPlatformConfig cfg;
    ASSERT_TRUE(parse_platform_config(cfg, config_path_,
                                      (tmp_dir_ / "hooks").string()));
    cfg.transfer_inactivity_timeout = std::chrono::seconds(1);
    ASSERT_TRUE(service_->initialize(std::move(cfg)));

    int fd = begin_start_update();

    io_.run();

    fs::path image_path = tmp_dir_ / "storage" / "CPU-IST.img";
    EXPECT_FALSE(fs::exists(image_path));

    ::close(fd);
}

TEST_F(IstServiceTest, StartUpdateReportsProgressFromDeclaredPayloadSize)
{
    IstPlatformConfig cfg;
    ASSERT_TRUE(parse_platform_config(cfg, config_path_,
                                      (tmp_dir_ / "hooks").string()));
    cfg.transfer_progress_interval = std::chrono::seconds(1);
    ASSERT_TRUE(service_->initialize(std::move(cfg)));

    std::vector<uint8_t> payload(4096, 0xAB);
    std::vector<uint8_t> pkg = build_pldm_package_with_component_info(payload);

    std::vector<uint8_t> reported;
    EXPECT_CALL(*publisher_, publish_activation_progress(::testing::_))
        .WillRepeatedly(
            [&reported](uint8_t progress) { reported.push_back(progress); });

    int fd = begin_start_update();

    size_t first = pkg.size() / 2;
    ASSERT_EQ(::write(fd, pkg.data(), first), static_cast<ssize_t>(first));

    boost::asio::steady_timer rest(io_, std::chrono::milliseconds(1500));
    rest.async_wait([&pkg, first, fd](const boost::system::error_code&) {
        size_t remaining = pkg.size() - first;
        EXPECT_EQ(::write(fd, pkg.data() + first, remaining),
                  static_cast<ssize_t>(remaining));
        ::close(fd);
    });

    io_.run();

    ASSERT_GE(reported.size(), 3U);
    EXPECT_EQ(reported.front(), 0);
    EXPECT_EQ(reported.back(), 100);
    EXPECT_GE(reported[1], 40);
    EXPECT_LE(reported[1], 60);
}

TEST_F(IstServiceTest, StartUpdateReportsProgressWithoutDeclaredPayloadSize)
{
    IstPlatformConfig cfg;
    ASSERT_TRUE(parse_platform_config(cfg, config_path_,
                                      (tmp_dir_ / "hooks").string()));
    cfg.transfer_progress_interval = std::chrono::seconds(1);
    ASSERT_TRUE(service_->initialize(std::move(cfg)));

    std::vector<uint8_t> payload(4096, 0xAB);
    std::vector<uint8_t> pkg = build_pldm_package(payload);

    std::vector<uint8_t> reported;
    EXPECT_CALL(*publisher_, publish_activation_progress(::testing::_))
        .WillRepeatedly(
            [&reported](uint8_t progress) { reported.push_back(progress); });

    int fd = begin_start_update();

    size_t first = pkg.size() / 2;
    ASSERT_EQ(::write(fd, pkg.data(), first), static_cast<ssize_t>(first));

    boost::asio::steady_timer rest(io_, std::chrono::milliseconds(1500));
    rest.async_wait([&pkg, first, fd](const boost::system::error_code&) {
        size_t remaining = pkg.size() - first;
        EXPECT_EQ(::write(fd, pkg.data() + first, remaining),
                  static_cast<ssize_t>(remaining));
        ::close(fd);
    });

    io_.run();

    ASSERT_GE(reported.size(), 3U);
    EXPECT_EQ(reported.front(), 0);
    EXPECT_EQ(reported.back(), 100);
    EXPECT_GT(reported[1], 0);
    EXPECT_LT(reported[1], 100);
}

TEST_F(IstServiceTest, StartUpdateAllowsNewTransferAfterCompletion)
{
    init_from_file(config_path_);

    const std::string raw1 = "first transfer";
    std::vector<uint8_t> payload1(raw1.begin(), raw1.end());
    auto pkg1 = build_pldm_package(payload1);

    int fd1 = begin_start_update();
    ASSERT_EQ(::write(fd1, pkg1.data(), pkg1.size()),
              static_cast<ssize_t>(pkg1.size()));
    ::close(fd1);
    io_.run();

    fs::path image_path = tmp_dir_ / "storage" / "CPU-IST.img";
    ASSERT_TRUE(fs::exists(image_path));

    io_.restart();

    const std::string raw2 = "second transfer";
    std::vector<uint8_t> payload2(raw2.begin(), raw2.end());
    auto pkg2 = build_pldm_package(payload2);

    int fd2 = begin_start_update();
    ASSERT_EQ(::write(fd2, pkg2.data(), pkg2.size()),
              static_cast<ssize_t>(pkg2.size()));
    ::close(fd2);
    io_.run();

    std::ifstream img(image_path, std::ios::binary);
    std::string content((std::istreambuf_iterator<char>(img)),
                        std::istreambuf_iterator<char>());
    EXPECT_EQ(content, raw2);
}

TEST_F(IstServiceTest, StartUpdateTruncatedTransferRemovesImageAndReleasesLock)
{
    init_from_file(config_path_);

    fs::path image_path = tmp_dir_ / "storage" / "CPU-IST.img";

    const std::string raw1 = "payload that gets cut off partway through";
    std::vector<uint8_t> payload1(raw1.begin(), raw1.end());
    auto pkg1 = build_pldm_package(payload1);

    // Send the complete header but only a few payload bytes, then drop the
    // connection mid-transfer.
    size_t partial = 64 + 5;
    ASSERT_LT(partial, pkg1.size());

    int fd1 = begin_start_update();
    ASSERT_EQ(::write(fd1, pkg1.data(), partial),
              static_cast<ssize_t>(partial));
    ::close(fd1);
    io_.run();

    // The payload CRC cannot match a truncated stream, so nothing is left
    // behind on disk.
    EXPECT_FALSE(fs::exists(image_path));

    io_.restart();

    // The update lock must have been released: a second, complete upload
    // succeeds (begin_start_update would throw if the service were still busy).
    const std::string raw2 = "second complete payload";
    std::vector<uint8_t> payload2(raw2.begin(), raw2.end());
    auto pkg2 = build_pldm_package(payload2);

    int fd2 = begin_start_update();
    ASSERT_EQ(::write(fd2, pkg2.data(), pkg2.size()),
              static_cast<ssize_t>(pkg2.size()));
    ::close(fd2);
    io_.run();

    ASSERT_TRUE(fs::exists(image_path));
    std::ifstream img2(image_path, std::ios::binary);
    std::string content2((std::istreambuf_iterator<char>(img2)),
                         std::istreambuf_iterator<char>());
    EXPECT_EQ(content2, raw2);
}

TEST_F(IstServiceTest, StartUpdateAcceptsOnResetApplyTime)
{
    init_from_file(config_path_);

    auto [readFd, writeFd] = make_upload_socket_pair();
    std::string object_path =
        service_->start_update(readFd, k_apply_time_on_reset);
    EXPECT_FALSE(object_path.empty());
    ::close(writeFd);
}

TEST_F(IstServiceTest, StartUpdateRejectsUnsupportedApplyTime)
{
    init_from_file(config_path_);

    auto [readFd, writeFd] = make_upload_socket_pair();
    EXPECT_THROW(service_->start_update(readFd, "not-a-valid-apply-time"),
                 ist_err::InvalidArgument);
    ::close(writeFd);
}

TEST_F(IstServiceTest, StartUpdateRejectsEmptyStoragePath)
{
    write_config(R"({
        "hookDirectory": ")" +
                 (tmp_dir_ / "hooks").string() + R"(",
        "hookPaths": {
            "istBootAssert": ")" +
                 (tmp_dir_ / "hooks/assert.sh").string() + R"(",
            "istBootDeassert": ")" +
                 (tmp_dir_ / "hooks/deassert.sh").string() + R"(",
            "resetSystem": ")" +
                 (tmp_dir_ / "hooks/reset.sh").string() + R"("
        },
        "storageConfig": {
            "vectorMountPath": ")" +
                 (tmp_dir_ / "vectors").string() + R"(",
            "resultStoragePath": ")" +
                 (tmp_dir_ / "results").string() + R"("
        },
        "softwareInventoryId": "IST_Vectors"
    })");
    init_from_file(config_path_);

    auto [readFd, writeFd] = make_upload_socket_pair();
    EXPECT_THROW(service_->start_update(readFd, k_apply_time_immediate),
                 ist_err::InternalFailure);
    ::close(writeFd);
}

// ----------------
// PLDM header validation / strip tests
// ----------------

TEST_F(IstServiceTest, StartUpdatePldmStripSucceeds)
{
    init_from_file(config_path_);

    const std::string raw_payload = "This is the ext4 image payload content!";
    std::vector<uint8_t> payload(raw_payload.begin(), raw_payload.end());
    auto pldm_pkg = build_pldm_package(payload);

    int fd = begin_start_update();
    ASSERT_EQ(::write(fd, pldm_pkg.data(), pldm_pkg.size()),
              static_cast<ssize_t>(pldm_pkg.size()));
    ::close(fd);
    io_.run();

    fs::path image_path = tmp_dir_ / "storage" / "CPU-IST.img";
    ASSERT_TRUE(fs::exists(image_path));
    EXPECT_EQ(fs::file_size(image_path), payload.size());

    std::ifstream img(image_path, std::ios::binary);
    std::string content((std::istreambuf_iterator<char>(img)),
                        std::istreambuf_iterator<char>());
    EXPECT_EQ(content, raw_payload);
}

TEST_F(IstServiceTest, StartUpdatePldmBadHeaderCrc)
{
    init_from_file(config_path_);

    const std::string raw_payload = "payload data";
    std::vector<uint8_t> payload(raw_payload.begin(), raw_payload.end());
    auto pldm_pkg = build_pldm_package(payload);

    // Corrupt a byte in the header (not the CRC field itself, but the data).
    pldm_pkg[10] ^= 0xFF;

    int fd = begin_start_update();
    ASSERT_EQ(::write(fd, pldm_pkg.data(), pldm_pkg.size()),
              static_cast<ssize_t>(pldm_pkg.size()));
    ::close(fd);
    io_.run();

    fs::path image_path = tmp_dir_ / "storage" / "CPU-IST.img";
    EXPECT_FALSE(fs::exists(image_path));
}

TEST_F(IstServiceTest, StartUpdatePldmBadPayloadCrc)
{
    init_from_file(config_path_);

    const std::string raw_payload = "payload data for crc test";
    std::vector<uint8_t> payload(raw_payload.begin(), raw_payload.end());
    auto pldm_pkg = build_pldm_package(payload);

    // Corrupt a payload byte (after the header) to invalidate payload CRC.
    pldm_pkg[pldm_pkg.size() - 1] ^= 0xFF;

    int fd = begin_start_update();
    ASSERT_EQ(::write(fd, pldm_pkg.data(), pldm_pkg.size()),
              static_cast<ssize_t>(pldm_pkg.size()));
    ::close(fd);
    io_.run();

    fs::path image_path = tmp_dir_ / "storage" / "CPU-IST.img";
    EXPECT_FALSE(fs::exists(image_path));
}

TEST_F(IstServiceTest, StartUpdatePldmFileTooSmall)
{
    init_from_file(config_path_);

    // Send fewer than 36 bytes — too small for a PLDM header.
    const std::string tiny = "too small";
    int fd = begin_start_update();
    ASSERT_EQ(::write(fd, tiny.data(), tiny.size()),
              static_cast<ssize_t>(tiny.size()));
    ::close(fd);
    io_.run();

    fs::path image_path = tmp_dir_ / "storage" / "CPU-IST.img";
    EXPECT_FALSE(fs::exists(image_path));
}

TEST_F(IstServiceTest, StartUpdatePldmBadUuidLogsError)
{
    init_from_file(config_path_);

    const std::string raw_payload = "payload data";
    std::vector<uint8_t> payload(raw_payload.begin(), raw_payload.end());
    auto pldm_pkg = build_pldm_package(payload);
    pldm_pkg[40] ^= 0xFF;

    testing::internal::CaptureStderr();
    int fd = begin_start_update();
    ASSERT_EQ(::write(fd, pldm_pkg.data(), pldm_pkg.size()),
              static_cast<ssize_t>(pldm_pkg.size()));
    ::close(fd);
    io_.run();
    std::string err = testing::internal::GetCapturedStderr();

    EXPECT_THAT(err, ::testing::HasSubstr("PLDM component UUID mismatch"));
}

TEST_F(IstServiceTest, StartUpdateBadUuidDoesNotTruncateExistingImage)
{
    init_from_file(config_path_);

    fs::path image_path = tmp_dir_ / "storage" / "CPU-IST.img";
    fs::create_directories(image_path.parent_path());
    static constexpr std::string_view k_existing = "existing-vector-image";
    {
        std::ofstream existing(image_path, std::ios::binary);
        existing << k_existing;
    }

    const std::string raw_payload = "payload data";
    std::vector<uint8_t> payload(raw_payload.begin(), raw_payload.end());
    auto pldm_pkg = build_pldm_package(payload);
    pldm_pkg[40] ^= 0xFF;

    int fd = begin_start_update();
    ASSERT_EQ(::write(fd, pldm_pkg.data(), pldm_pkg.size()),
              static_cast<ssize_t>(pldm_pkg.size()));
    ::close(fd);
    io_.run();

    ASSERT_TRUE(fs::exists(image_path));
    std::ifstream img(image_path, std::ios::binary);
    std::string content((std::istreambuf_iterator<char>(img)),
                        std::istreambuf_iterator<char>());
    EXPECT_EQ(content, k_existing);
}

TEST_F(IstServiceTest, StartUpdatePldmBadHeaderCrcLogsError)
{
    init_from_file(config_path_);

    const std::string raw_payload = "payload data";
    std::vector<uint8_t> payload(raw_payload.begin(), raw_payload.end());
    auto pldm_pkg = build_pldm_package(payload);
    pldm_pkg[20] ^= 0xFF;

    testing::internal::CaptureStderr();
    int fd = begin_start_update();
    ASSERT_EQ(::write(fd, pldm_pkg.data(), pldm_pkg.size()),
              static_cast<ssize_t>(pldm_pkg.size()));
    ::close(fd);
    io_.run();
    std::string err = testing::internal::GetCapturedStderr();

    EXPECT_THAT(err, ::testing::HasSubstr("PLDM header CRC mismatch"));
}

TEST_F(IstServiceTest, StartUpdatePldmBadPayloadCrcLogsError)
{
    init_from_file(config_path_);

    const std::string raw_payload = "payload data for crc test";
    std::vector<uint8_t> payload(raw_payload.begin(), raw_payload.end());
    auto pldm_pkg = build_pldm_package(payload);
    pldm_pkg[pldm_pkg.size() - 1] ^= 0xFF;

    testing::internal::CaptureStderr();
    int fd = begin_start_update();
    ASSERT_EQ(::write(fd, pldm_pkg.data(), pldm_pkg.size()),
              static_cast<ssize_t>(pldm_pkg.size()));
    ::close(fd);
    io_.run();
    std::string err = testing::internal::GetCapturedStderr();

    EXPECT_THAT(err, ::testing::HasSubstr("PLDM payload CRC mismatch"));
}

TEST_F(IstServiceTest, StartUpdatePldmRejectsOldRevision)
{
    init_from_file(config_path_);

    // Build a header with revision 3 (no payload checksum).
    constexpr uint16_t header_size = 64;
    std::vector<uint8_t> hdr(header_size, 0);
    std::memcpy(hdr.data(), k_test_pldm_package_id.data(),
                k_test_pldm_package_id.size());
    hdr[16] = 3;
    write_u16_le(&hdr[17], header_size);
    write_ist_vectors_component_descriptor(hdr, 36);
    uint32_t header_crc = test_crc32(hdr.data(), header_size - 4);
    write_u32_le(&hdr[header_size - 4], header_crc);

    const std::string raw = "payload";
    hdr.insert(hdr.end(), raw.begin(), raw.end());

    int fd = begin_start_update();
    ASSERT_EQ(::write(fd, hdr.data(), hdr.size()),
              static_cast<ssize_t>(hdr.size()));
    ::close(fd);
    io_.run();

    fs::path image_path = tmp_dir_ / "storage" / "CPU-IST.img";
    EXPECT_FALSE(fs::exists(image_path));
}

TEST_F(IstServiceTest, StartUpdatePldmZeroLengthPayload)
{
    init_from_file(config_path_);

    std::vector<uint8_t> payload; // empty
    auto pldm_pkg = build_pldm_package(payload);

    int fd = begin_start_update();
    ASSERT_EQ(::write(fd, pldm_pkg.data(), pldm_pkg.size()),
              static_cast<ssize_t>(pldm_pkg.size()));
    ::close(fd);
    io_.run();

    fs::path image_path = tmp_dir_ / "storage" / "CPU-IST.img";
    ASSERT_TRUE(fs::exists(image_path));
    EXPECT_EQ(fs::file_size(image_path), 0u);
}

TEST_F(IstServiceTest, StartUpdatePldmStripMultiChunk)
{
    init_from_file(config_path_);

    // Payload larger than one 64 KiB strip chunk to exercise the async loop.
    std::vector<uint8_t> payload(200000, 0xAB);
    auto pldm_pkg = build_pldm_package(payload);

    int fd = begin_start_update();
    ASSERT_EQ(::write(fd, pldm_pkg.data(), pldm_pkg.size()),
              static_cast<ssize_t>(pldm_pkg.size()));
    ::close(fd);
    io_.run();

    fs::path image_path = tmp_dir_ / "storage" / "CPU-IST.img";
    ASSERT_TRUE(fs::exists(image_path));
    EXPECT_EQ(fs::file_size(image_path), payload.size());

    std::ifstream img(image_path, std::ios::binary);
    std::vector<uint8_t> content((std::istreambuf_iterator<char>(img)),
                                 std::istreambuf_iterator<char>());
    EXPECT_EQ(content, payload);
}

// ----------------
// Version publishing tests
// ----------------

TEST_F(IstServiceTest, ReadAndPublishVersionSucceeds)
{
    std::ofstream(tmp_dir_ / "vectors" / "version.txt") << "1.2.3-abc";

    EXPECT_CALL(*publisher_, publish_version("1.2.3-abc")).Times(1);
    ASSERT_TRUE(init_from_file(config_path_));
}

TEST_F(IstServiceTest, ReadAndPublishVersionMissingFile)
{
    EXPECT_CALL(*publisher_, publish_version(testing::_)).Times(0);
    ASSERT_TRUE(init_from_file(config_path_));
}

TEST_F(IstServiceTest, ReadAndPublishVersionEmptyFile)
{
    std::ofstream(tmp_dir_ / "vectors" / "version.txt") << "";

    EXPECT_CALL(*publisher_, publish_version(testing::_)).Times(0);
    ASSERT_TRUE(init_from_file(config_path_));
}

TEST_F(IstServiceTest, ReadAndPublishVersionWhitespaceOnly)
{
    std::ofstream(tmp_dir_ / "vectors" / "version.txt") << "   \t\n";

    EXPECT_CALL(*publisher_, publish_version(testing::_)).Times(0);
    ASSERT_TRUE(init_from_file(config_path_));
}

TEST_F(IstServiceTest, ReadAndPublishVersionTrimWhitespace)
{
    std::ofstream(tmp_dir_ / "vectors" / "version.txt") << "  1.2.3 \t";

    EXPECT_CALL(*publisher_, publish_version("1.2.3")).Times(1);
    ASSERT_TRUE(init_from_file(config_path_));
}

TEST_F(IstServiceTest, ReadAndPublishVersionMultipleLines)
{
    std::ofstream(tmp_dir_ / "vectors" / "version.txt") << "1.2.3\nextra\n";

    EXPECT_CALL(*publisher_, publish_version("1.2.3")).Times(1);
    ASSERT_TRUE(init_from_file(config_path_));
}

TEST_F(IstServiceTest, ReadAndPublishVersionVeryLongString)
{
    std::string long_version(4096, 'x');
    std::ofstream(tmp_dir_ / "vectors" / "version.txt") << long_version;

    std::string truncated(256, 'x');
    EXPECT_CALL(*publisher_, publish_version(truncated)).Times(1);
    ASSERT_TRUE(init_from_file(config_path_));
}

// ----------------
// Activation state on initialization tests
// ----------------

TEST_F(IstServiceTest, InitNoImagePublishesActivationFailed)
{
    EXPECT_CALL(*publisher_, publish_activation(StrEq(k_activation_failed)))
        .Times(1);
    ASSERT_TRUE(init_from_file(config_path_));
}

TEST_F(IstServiceTest, InitNoStoragePathPublishesActivationFailed)
{
    write_config(R"({
        "hookDirectory": ")" +
                 (tmp_dir_ / "hooks").string() + R"(",
        "hookPaths": {
            "istBootAssert": ")" +
                 (tmp_dir_ / "hooks/assert.sh").string() + R"(",
            "istBootDeassert": ")" +
                 (tmp_dir_ / "hooks/deassert.sh").string() + R"(",
            "resetSystem": ")" +
                 (tmp_dir_ / "hooks/reset.sh").string() + R"("
        },
        "storageConfig": {
            "vectorMountPath": "",
            "vectorStoragePath": "",
            "resultStoragePath": ")" +
                 (tmp_dir_ / "results").string() + R"("
        },
        "softwareInventoryId": "IST_Vectors"
    })");

    EXPECT_CALL(*publisher_, publish_activation(StrEq(k_activation_failed)))
        .Times(1);
    ASSERT_TRUE(init_from_file(config_path_));
}

TEST_F(IstServiceTest, InitNoImageDoesNotPublishActivationActive)
{
    EXPECT_CALL(*publisher_, publish_activation(StrEq(k_activation_failed)));
    EXPECT_CALL(*publisher_, publish_activation(StrEq(k_activation_active)))
        .Times(0);
    ASSERT_TRUE(init_from_file(config_path_));
}

// Telemetry consumers read Version alongside the activation state, so the
// version has to be in place before the state that advertises it.
TEST_F(IstServiceTest, InitPublishesVersionBeforeActivation)
{
    std::ofstream(tmp_dir_ / "vectors" / "version.txt") << "1.2.3";

    ::testing::InSequence seq;
    EXPECT_CALL(*publisher_, publish_version("1.2.3")).Times(1);
    EXPECT_CALL(*publisher_, publish_activation(StrEq(k_activation_failed)))
        .Times(1);
    ASSERT_TRUE(init_from_file(config_path_));
}

// ----------------
// Event log emission tests
// ----------------

TEST_F(IstServiceTest, ItmMismatchEmitsEventLog)
{
    init_from_file(config_path_);

    DoneCb assert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { assert_done = std::move(done); });

    DoneCb power_done;
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([&](DoneCb done) { power_done = std::move(done); });

    ItmDoneCb itm_done;
    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([&](const IstTestConfig&, const IstPlatformConfig&,
                      ItmDoneCb done,
                      ProgressCb) { itm_done = std::move(done); });

    DoneCb deassert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&, std::chrono::seconds) {
            deassert_done = std::move(done);
        });

    EXPECT_CALL(*publisher_,
                emit_event_log(::testing::_, ::testing::_, ::testing::_))
        .WillOnce([](const std::string& message, const std::string& severity,
                     const std::map<std::string, std::string>& data) {
            EXPECT_EQ(message, "IST failed");
            EXPECT_EQ(severity,
                      "xyz.openbmc_project.Logging.Entry.Level.Warning");
            EXPECT_EQ(data.at("REDFISH_MESSAGE_ID"),
                      "Platform.1.0.PlatformError");
            EXPECT_EQ(data.at("IST_TYPE"), "CPU");
            EXPECT_EQ(data.at("IST_RESULT"), "Failed");
        });

    ParamMap params;
    start_ist(params);
    assert_done(true);
    power_done(true);
    itm_done(8); // IST_MISMATCH
    io_.run();
    io_.restart();

    deassert_done(true);
    io_.run();
    io_.restart();

    EXPECT_EQ(service_->state().status, IstStatus::failed);
    EXPECT_EQ(service_->state().stage, IstStage::idle);
}

TEST_F(IstServiceTest, ItmPlatformErrorEmitsEventLog)
{
    init_from_file(config_path_);

    DoneCb assert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { assert_done = std::move(done); });

    DoneCb power_done;
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([&](DoneCb done) { power_done = std::move(done); });

    ItmDoneCb itm_done;
    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([&](const IstTestConfig&, const IstPlatformConfig&,
                      ItmDoneCb done,
                      ProgressCb) { itm_done = std::move(done); });

    DoneCb deassert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&, std::chrono::seconds) {
            deassert_done = std::move(done);
        });

    EXPECT_CALL(*publisher_,
                emit_event_log(::testing::_, ::testing::_, ::testing::_))
        .WillOnce([](const std::string& message, const std::string& severity,
                     const std::map<std::string, std::string>& data) {
            EXPECT_EQ(message, "IST failed");
            EXPECT_EQ(severity,
                      "xyz.openbmc_project.Logging.Entry.Level.Warning");
            EXPECT_EQ(data.at("REDFISH_MESSAGE_ID"),
                      "Platform.1.0.PlatformError");
            EXPECT_EQ(data.at("IST_TYPE"), "CPU");
            EXPECT_EQ(data.at("IST_RESULT"), "Error");
        });

    ParamMap params;
    start_ist(params);
    assert_done(true);
    power_done(true);
    itm_done(14); // IST_PLATFORM_ERROR
    io_.run();
    io_.restart();

    deassert_done(true);
    io_.run();
    io_.restart();

    EXPECT_EQ(service_->state().status, IstStatus::failed);
    EXPECT_EQ(service_->state().stage, IstStage::idle);
}

TEST_F(IstServiceTest, PlatformErrorIncludesMarkerFiles)
{
    init_from_file(config_path_);

    DoneCb assert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { assert_done = std::move(done); });

    DoneCb power_done;
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([&](DoneCb done) { power_done = std::move(done); });

    ItmDoneCb itm_done;
    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([&](const IstTestConfig&, const IstPlatformConfig&,
                      ItmDoneCb done,
                      ProgressCb) { itm_done = std::move(done); });

    DoneCb deassert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&, std::chrono::seconds) {
            deassert_done = std::move(done);
        });

    EXPECT_CALL(*publisher_,
                emit_event_log(::testing::_, ::testing::_, ::testing::_))
        .WillOnce([](const std::string&, const std::string&,
                     const std::map<std::string, std::string>& data) {
            const auto& msg = data.at("IST_MESSAGE");
            EXPECT_THAT(msg, ::testing::HasSubstr("PWR_BRAKE"));
            EXPECT_THAT(msg, ::testing::HasSubstr("THERMAL_FAULT"));
        });

    ParamMap params;
    start_ist(params);
    assert_done(true);
    power_done(true);

    fs::create_directories("/tmp/ist/err_marker");
    std::ofstream("/tmp/ist/err_marker/PWR_BRAKE") << "asserted";
    std::ofstream("/tmp/ist/err_marker/THERMAL_FAULT") << "asserted";

    itm_done(14);
    io_.run();
    io_.restart();
    deassert_done(true);
    io_.run();
    io_.restart();

    fs::remove_all("/tmp/ist/err_marker");
}

TEST_F(IstServiceTest, PreExistingActiveMarkersContinueToIst)
{
    init_from_file(config_path_);

    DoneCb assert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { assert_done = std::move(done); });

    DoneCb power_done;
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([&](DoneCb done) { power_done = std::move(done); });

    fs::create_directories("/tmp/ist/err_marker");
    std::ofstream("/tmp/ist/err_marker/PWR_BRAKE") << "asserted";

    ParamMap params;
    start_ist(params);
    assert_done(true);

    EXPECT_EQ(service_->state().stage, IstStage::pending_power_cycle);
    EXPECT_TRUE(fs::exists("/tmp/ist/err_marker/PWR_BRAKE"));

    fs::remove_all("/tmp/ist/err_marker");
}

TEST_F(IstServiceTest, DeassertedMarkersCleanedUpAtStart)
{
    init_from_file(config_path_);

    DoneCb assert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { assert_done = std::move(done); });

    DoneCb power_done;
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([&](DoneCb done) { power_done = std::move(done); });

    fs::create_directories("/tmp/ist/err_marker");
    std::ofstream("/tmp/ist/err_marker/PWR_BRAKE") << "deasserted";

    ParamMap params;
    start_ist(params);
    assert_done(true);

    EXPECT_EQ(service_->state().stage, IstStage::pending_power_cycle);
    EXPECT_FALSE(fs::exists("/tmp/ist/err_marker/PWR_BRAKE"));

    fs::remove_all("/tmp/ist/err_marker");
}

TEST_F(IstServiceTest, ResultsPreservedWhenCollateralVerificationFails)
{
    init_from_file(config_path_);

    // Create a fake result from a previous run
    std::ofstream(tmp_dir_ / "results" / "prev_result.txt") << "data";
    fs::create_directories("/tmp/ist/err_marker");
    std::ofstream("/tmp/ist/err_marker/PWR_BRAKE") << "asserted";

    // Remove vectors so collateral verification fails
    fs::remove_all(tmp_dir_ / "vectors");

    ParamMap params;
    EXPECT_THROW(service_->start_ist(params), ist_err::ResourceNotFound);
    EXPECT_EQ(service_->state().status, IstStatus::aborted);

    // Previous results and markers should still be intact
    EXPECT_TRUE(fs::exists(tmp_dir_ / "results" / "prev_result.txt"));
    EXPECT_TRUE(fs::exists("/tmp/ist/err_marker/PWR_BRAKE"));

    fs::remove_all("/tmp/ist/err_marker");
}

TEST_F(IstServiceTest, ItmSuccessDoesNotEmitEventLog)
{
    init_from_file(config_path_);

    DoneCb assert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { assert_done = std::move(done); });

    DoneCb power_done;
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([&](DoneCb done) { power_done = std::move(done); });

    ItmDoneCb itm_done;
    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([&](const IstTestConfig&, const IstPlatformConfig&,
                      ItmDoneCb done,
                      ProgressCb) { itm_done = std::move(done); });

    DoneCb deassert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&, std::chrono::seconds) {
            deassert_done = std::move(done);
        });

    EXPECT_CALL(*publisher_,
                emit_event_log(::testing::_, ::testing::_, ::testing::_))
        .Times(0);

    ParamMap params;
    start_ist(params);
    assert_done(true);
    power_done(true);
    itm_done(0); // Success
    io_.run();
    io_.restart();

    deassert_done(true);
    io_.run();
    io_.restart();

    EXPECT_EQ(service_->state().status, IstStatus::completed);
    EXPECT_EQ(service_->state().stage, IstStage::idle);
}

TEST_F(IstServiceTest, ItmInfraFailureDoesNotEmitEventLog)
{
    init_from_file(config_path_);

    DoneCb assert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { assert_done = std::move(done); });

    DoneCb power_done;
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([&](DoneCb done) { power_done = std::move(done); });

    ItmDoneCb itm_done;
    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([&](const IstTestConfig&, const IstPlatformConfig&,
                      ItmDoneCb done,
                      ProgressCb) { itm_done = std::move(done); });

    DoneCb deassert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&, std::chrono::seconds) {
            deassert_done = std::move(done);
        });

    EXPECT_CALL(*publisher_,
                emit_event_log(::testing::_, ::testing::_, ::testing::_))
        .Times(0);

    ParamMap params;
    start_ist(params);
    assert_done(true);
    power_done(true);
    itm_done(-1); // Infra failure (e.g. timeout, spawn error)
    io_.run();
    io_.restart();

    deassert_done(true);
    io_.run();
    io_.restart();

    EXPECT_EQ(service_->state().status, IstStatus::failed);
    EXPECT_EQ(service_->state().stage, IstStage::idle);
}

// ----------------
// archive_results tests
// ----------------

TEST(ArchiveResultsTest, ArchivesFilesAndDeletesOriginals)
{
    fs::path tmp_dir = fs::temp_directory_path() /
                       ("archive_test_" + std::to_string(getpid()));
    fs::create_directories(tmp_dir);

    std::ofstream(tmp_dir / "file1.txt") << "hello";
    std::ofstream(tmp_dir / "file2.gz") << std::string(1024, 'X');

    EXPECT_TRUE(archive_results(tmp_dir));

    EXPECT_TRUE(fs::exists(tmp_dir / "ist_results.tar.gz"));
    EXPECT_FALSE(fs::exists(tmp_dir / "file1.txt"));
    EXPECT_FALSE(fs::exists(tmp_dir / "file2.gz"));
    EXPECT_GT(fs::file_size(tmp_dir / "ist_results.tar.gz"), 0u);

    fs::remove_all(tmp_dir);
}

TEST(ArchiveResultsTest, ReturnsFalseOnEmptyDirectory)
{
    fs::path tmp_dir = fs::temp_directory_path() /
                       ("archive_empty_" + std::to_string(getpid()));
    fs::create_directories(tmp_dir);

    EXPECT_FALSE(archive_results(tmp_dir));
    EXPECT_FALSE(fs::exists(tmp_dir / "ist_results.tar.gz"));

    fs::remove_all(tmp_dir);
}

TEST(ArchiveResultsTest, SkipsExistingArchiveFile)
{
    fs::path tmp_dir = fs::temp_directory_path() /
                       ("archive_skip_" + std::to_string(getpid()));
    fs::create_directories(tmp_dir);

    std::ofstream(tmp_dir / "ist_results.tar.gz") << "old archive";
    std::ofstream(tmp_dir / "data.txt") << "new data";

    EXPECT_TRUE(archive_results(tmp_dir));

    EXPECT_TRUE(fs::exists(tmp_dir / "ist_results.tar.gz"));
    EXPECT_FALSE(fs::exists(tmp_dir / "data.txt"));

    fs::remove_all(tmp_dir);
}

// ----------------
// getResultsFd tests
// ----------------

TEST_F(IstServiceTest, GetResultsFdReturnsValidFdWhenArchiveExists)
{
    init_from_file(config_path_);

    fs::path results_dir = tmp_dir_ / "results";
    std::ofstream(results_dir / "ist_results.tar.gz") << "archive data";

    int fd = static_cast<int>(service_->get_results_fd());
    EXPECT_GE(fd, 0);

    char buf[64] = {};
    ssize_t n = ::read(fd, buf, sizeof(buf));
    EXPECT_EQ(std::string(buf, static_cast<size_t>(n)), "archive data");
    ::close(fd);
}

TEST_F(IstServiceTest, GetResultsFdThrowsWhenNoArchive)
{
    init_from_file(config_path_);

    EXPECT_THROW(service_->get_results_fd(), ist_err::ResourceNotFound);
}

TEST_F(IstServiceTest, GetResultsFdThrowsWhenArchiveTooLarge)
{
    init_from_file(config_path_);

    fs::path results_dir = tmp_dir_ / "results";
    fs::path archive = results_dir / "ist_results.tar.gz";

    // Create a file just over the 50MB limit via truncate
    std::ofstream ofs(archive, std::ios::binary);
    ofs.seekp(50LL * 1024 * 1024);
    ofs.put('\0');
    ofs.close();

    EXPECT_THROW(service_->get_results_fd(), ist_err::InternalFailure);
}

TEST_F(IstServiceTest, StartIstCleansUpOldResults)
{
    init_from_file(config_path_);

    fs::path results_dir = tmp_dir_ / "results";
    std::ofstream(results_dir / "ist_results.tar.gz") << "stale archive";
    std::ofstream(results_dir / "leftover.gz") << "stale data";
    EXPECT_TRUE(fs::exists(results_dir / "ist_results.tar.gz"));
    EXPECT_TRUE(fs::exists(results_dir / "leftover.gz"));

    ParamMap params;
    start_ist(params);

    EXPECT_FALSE(fs::exists(results_dir / "ist_results.tar.gz"));
    EXPECT_FALSE(fs::exists(results_dir / "leftover.gz"));
    EXPECT_TRUE(fs::exists(results_dir));
}

// ----------------
// CPU discovery tests
// ----------------

using CpuDoneCb =
    std::move_only_function<void(const std::vector<std::string>&) const>;

TEST_F(IstServiceTest, CpuDiscoverySetsTwoCpuSocketList)
{
    init_from_file(config_path_);

    service_->set_cpu_discoverer([](CpuDoneCb done) {
        done({"/xyz/openbmc_project/inventory/system/chassis/CPU_0",
              "/xyz/openbmc_project/inventory/system/chassis/CPU_1"});
    });

    IstTestConfig captured_cfg;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([](const std::string&, const std::string&, DoneCb done,
                     const std::vector<std::string>&,
                     std::chrono::seconds) { done(true); });
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([](DoneCb done) { done(true); });
    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([&](const IstTestConfig& cfg, const IstPlatformConfig&,
                      ItmDoneCb done, ProgressCb) {
            captured_cfg = cfg;
            done(0);
        });
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([](const std::string&, const std::string&, DoneCb done,
                     const std::vector<std::string>&,
                     std::chrono::seconds) { done(true); });

    start_ist();
    io_.run();
    io_.restart();

    ASSERT_TRUE(captured_cfg.custom_socket_list.has_value());
    EXPECT_EQ(*captured_cfg.custom_socket_list, "0,1");
}

TEST_F(IstServiceTest, CpuDiscoverySetsOneCpuSocketList)
{
    init_from_file(config_path_);

    service_->set_cpu_discoverer([](CpuDoneCb done) {
        done({"/xyz/openbmc_project/inventory/system/chassis/CPU_0"});
    });

    IstTestConfig captured_cfg;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([](const std::string&, const std::string&, DoneCb done,
                     const std::vector<std::string>&,
                     std::chrono::seconds) { done(true); });
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([](DoneCb done) { done(true); });
    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([&](const IstTestConfig& cfg, const IstPlatformConfig&,
                      ItmDoneCb done, ProgressCb) {
            captured_cfg = cfg;
            done(0);
        });
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([](const std::string&, const std::string&, DoneCb done,
                     const std::vector<std::string>&,
                     std::chrono::seconds) { done(true); });

    start_ist();
    io_.run();
    io_.restart();

    ASSERT_TRUE(captured_cfg.custom_socket_list.has_value());
    EXPECT_EQ(*captured_cfg.custom_socket_list, "0");
}

TEST_F(IstServiceTest, CpuDiscoveryEmptyFailsIst)
{
    init_from_file(config_path_);

    service_->set_cpu_discoverer([](CpuDoneCb done) { done({}); });

    start_ist();

    EXPECT_EQ(service_->state().stage, IstStage::idle);
    EXPECT_EQ(service_->state().status, IstStatus::failed);
}

TEST_F(IstServiceTest, UserSocketListSkipsCpuDiscovery)
{
    init_from_file(config_path_);

    bool discoverer_called = false;
    service_->set_cpu_discoverer([&](CpuDoneCb done) {
        discoverer_called = true;
        done({"/xyz/openbmc_project/inventory/system/chassis/CPU_0"});
    });

    IstTestConfig captured_cfg;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([](const std::string&, const std::string&, DoneCb done,
                     const std::vector<std::string>&,
                     std::chrono::seconds) { done(true); });
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([](DoneCb done) { done(true); });
    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([&](const IstTestConfig& cfg, const IstPlatformConfig&,
                      ItmDoneCb done, ProgressCb) {
            captured_cfg = cfg;
            done(0);
        });
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([](const std::string&, const std::string&, DoneCb done,
                     const std::vector<std::string>&,
                     std::chrono::seconds) { done(true); });

    ParamMap params;
    params["customSocketList"] = std::string("3");
    start_ist(params);
    io_.run();
    io_.restart();

    EXPECT_FALSE(discoverer_called);
    ASSERT_TRUE(captured_cfg.custom_socket_list.has_value());
    EXPECT_EQ(*captured_cfg.custom_socket_list, "3");
}

TEST_F(IstServiceTest, CpuDiscoveryOutOfOrderPathsSorted)
{
    init_from_file(config_path_);

    service_->set_cpu_discoverer([](CpuDoneCb done) {
        done({"/xyz/openbmc_project/inventory/system/chassis/CPU_1",
              "/xyz/openbmc_project/inventory/system/chassis/CPU_0"});
    });

    IstTestConfig captured_cfg;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([](const std::string&, const std::string&, DoneCb done,
                     const std::vector<std::string>&,
                     std::chrono::seconds) { done(true); });
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([](DoneCb done) { done(true); });
    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([&](const IstTestConfig& cfg, const IstPlatformConfig&,
                      ItmDoneCb done, ProgressCb) {
            captured_cfg = cfg;
            done(0);
        });
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([](const std::string&, const std::string&, DoneCb done,
                     const std::vector<std::string>&,
                     std::chrono::seconds) { done(true); });

    start_ist();
    io_.run();
    io_.restart();

    ASSERT_TRUE(captured_cfg.custom_socket_list.has_value());
    EXPECT_EQ(*captured_cfg.custom_socket_list, "0,1");
}

TEST_F(IstServiceTest, CpuDiscoveryDeduplicatesRepresentations)
{
    init_from_file(config_path_);

    // Entity Manager may expose the same physical socket under more than one
    // inventory path (e.g. .../system/component/CPU_0 and
    // .../system/cpu/CPU_0). Discovery must collapse these to one socket per
    // number, not fail the contiguity check on the repeated basenames.
    service_->set_cpu_discoverer([](CpuDoneCb done) {
        done({"/xyz/openbmc_project/inventory/system/component/CPU_0",
              "/xyz/openbmc_project/inventory/system/component/CPU_1",
              "/xyz/openbmc_project/inventory/system/cpu/CPU_0",
              "/xyz/openbmc_project/inventory/system/cpu/CPU_1"});
    });

    IstTestConfig captured_cfg;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([](const std::string&, const std::string&, DoneCb done,
                     const std::vector<std::string>&,
                     std::chrono::seconds) { done(true); });
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([](DoneCb done) { done(true); });
    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([&](const IstTestConfig& cfg, const IstPlatformConfig&,
                      ItmDoneCb done, ProgressCb) {
            captured_cfg = cfg;
            done(0);
        });
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([](const std::string&, const std::string&, DoneCb done,
                     const std::vector<std::string>&,
                     std::chrono::seconds) { done(true); });

    start_ist();
    io_.run();
    io_.restart();

    ASSERT_TRUE(captured_cfg.custom_socket_list.has_value());
    EXPECT_EQ(*captured_cfg.custom_socket_list, "0,1");
}

TEST_F(IstServiceTest, CpuDiscoveryDeduplicatesSingleSocketRepresentations)
{
    init_from_file(config_path_);

    // Single-CPU system: the one physical socket is still exposed under two
    // paths (.../system/component/CPU_0 and .../system/cpu/CPU_0). Discovery
    // must collapse these to socket 0 rather than reading [0, 0] and failing
    // the contiguity check ("expected socket 1, found 0").
    service_->set_cpu_discoverer([](CpuDoneCb done) {
        done({"/xyz/openbmc_project/inventory/system/component/CPU_0",
              "/xyz/openbmc_project/inventory/system/cpu/CPU_0"});
    });

    IstTestConfig captured_cfg;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([](const std::string&, const std::string&, DoneCb done,
                     const std::vector<std::string>&,
                     std::chrono::seconds) { done(true); });
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([](DoneCb done) { done(true); });
    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([&](const IstTestConfig& cfg, const IstPlatformConfig&,
                      ItmDoneCb done, ProgressCb) {
            captured_cfg = cfg;
            done(0);
        });
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([](const std::string&, const std::string&, DoneCb done,
                     const std::vector<std::string>&,
                     std::chrono::seconds) { done(true); });

    start_ist();
    io_.run();
    io_.restart();

    ASSERT_TRUE(captured_cfg.custom_socket_list.has_value());
    EXPECT_EQ(*captured_cfg.custom_socket_list, "0");
}

TEST_F(IstServiceTest, CpuDiscoveryNonContiguousSocketsFails)
{
    init_from_file(config_path_);

    service_->set_cpu_discoverer([](CpuDoneCb done) {
        done({"/xyz/openbmc_project/inventory/system/chassis/CPU_1"});
    });

    start_ist();

    EXPECT_EQ(service_->state().stage, IstStage::idle);
    EXPECT_EQ(service_->state().status, IstStatus::failed);
}

TEST_F(IstServiceTest, CpuDiscoveryBadPathFails)
{
    init_from_file(config_path_);

    service_->set_cpu_discoverer([](CpuDoneCb done) {
        done({"/xyz/openbmc_project/inventory/system/chassis/CPU0"});
    });

    start_ist();

    EXPECT_EQ(service_->state().stage, IstStage::idle);
    EXPECT_EQ(service_->state().status, IstStatus::failed);
}

TEST_F(IstServiceTest, NoCpuDiscovererSkipsDiscovery)
{
    init_from_file(config_path_);

    std::move_only_function<void(bool) const> assert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { assert_done = std::move(done); });

    start_ist();

    EXPECT_EQ(service_->state().stage, IstStage::pending_ist_boot);
    ASSERT_TRUE(assert_done);
}

// ----------------
// Service log tee tests
// ----------------

TEST_F(IstServiceTest, ServiceLogCreatedOnStartIst)
{
    init_from_file(config_path_);

    fs::path log_path = tmp_dir_ / "results" / "IST_service.log";
    EXPECT_FALSE(fs::exists(log_path));

    start_ist();

    EXPECT_TRUE(fs::exists(log_path));
}

TEST_F(IstServiceTest, ServiceLogCapturesServiceMessages)
{
    init_from_file(config_path_);

    DoneCb assert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { assert_done = std::move(done); });

    start_ist();

    // Read before the cleanup archive runs, which takes the loose log file
    assert_done(false);

    fs::path log_path = tmp_dir_ / "results" / "IST_service.log";
    ASSERT_TRUE(fs::exists(log_path));

    std::ifstream f(log_path);
    std::string content((std::istreambuf_iterator<char>(f)), {});
    EXPECT_THAT(content,
                ::testing::HasSubstr(
                    "IST_ERROR: category=HOOK, reason=ist_boot_assert_failed"));
}

TEST_F(IstServiceTest, ServiceLogDetachedOnIdle)
{
    init_from_file(config_path_);

    DoneCb assert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { assert_done = std::move(done); });

    start_ist();
    EXPECT_NE(service_log_slot(), nullptr);

    assert_done(false);
    io_.run();
    io_.restart();
    EXPECT_EQ(service_->state().stage, IstStage::idle);

    EXPECT_EQ(service_log_slot(), nullptr);
}

// ----------------
// IST_ERROR structured error message tests
// ----------------

TEST_F(IstServiceTest, ErrorCollateralVerificationFailed)
{
    fs::remove_all(tmp_dir_ / "vectors");
    init_from_file(config_path_);

    testing::internal::CaptureStderr();
    ParamMap params;
    EXPECT_THROW(service_->start_ist(params), ist_err::ResourceNotFound);
    std::string err = testing::internal::GetCapturedStderr();

    EXPECT_THAT(
        err, ::testing::HasSubstr(
                 "IST_ERROR: category=COLLATERAL, reason=verification_failed"));
}

TEST_F(IstServiceTest, ErrorHookAssertNotFound)
{
    write_config(R"({
        "hookDirectory": ")" +
                 (tmp_dir_ / "hooks").string() + R"(",
        "hookPaths": {
            "istBootDeassert": ")" +
                 (tmp_dir_ / "hooks/deassert.sh").string() + R"("
        },
        "storageConfig": {
            "vectorMountPath": ")" +
                 (tmp_dir_ / "vectors").string() + R"(",
            "vectorStoragePath": ")" +
                 (tmp_dir_ / "storage").string() + R"(",
            "resultStoragePath": ")" +
                 (tmp_dir_ / "results").string() + R"("
        },
        "softwareInventoryId": "IST_Vectors"
    })");
    init_from_file(config_path_);

    testing::internal::CaptureStderr();
    ParamMap params;
    EXPECT_THROW(service_->start_ist(params), ist_err::InternalFailure);
    std::string err = testing::internal::GetCapturedStderr();

    EXPECT_THAT(
        err, ::testing::HasSubstr(
                 "IST_ERROR: category=HOOK, reason=ist_boot_assert_not_found"));
}

TEST_F(IstServiceTest, ErrorHookAssertFailed)
{
    init_from_file(config_path_);

    DoneCb assert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { assert_done = std::move(done); });

    testing::internal::CaptureStderr();
    start_ist();
    assert_done(false);
    std::string err = testing::internal::GetCapturedStderr();

    EXPECT_THAT(err,
                ::testing::HasSubstr(
                    "IST_ERROR: category=HOOK, reason=ist_boot_assert_failed"));
}

TEST_F(IstServiceTest, ErrorHookDeassertNotFound)
{
    write_config(R"({
        "hookDirectory": ")" +
                 (tmp_dir_ / "hooks").string() + R"(",
        "hookPaths": {
            "istBootAssert": ")" +
                 (tmp_dir_ / "hooks/assert.sh").string() + R"("
        },
        "storageConfig": {
            "vectorMountPath": ")" +
                 (tmp_dir_ / "vectors").string() + R"(",
            "vectorStoragePath": ")" +
                 (tmp_dir_ / "storage").string() + R"(",
            "resultStoragePath": ")" +
                 (tmp_dir_ / "results").string() + R"("
        },
        "softwareInventoryId": "IST_Vectors"
    })");
    init_from_file(config_path_);

    testing::internal::CaptureStderr();
    ParamMap params;
    EXPECT_THROW(service_->start_ist(params), ist_err::InternalFailure);
    std::string err = testing::internal::GetCapturedStderr();

    EXPECT_THAT(
        err,
        ::testing::HasSubstr(
            "IST_ERROR: category=HOOK, reason=ist_boot_deassert_not_found"));
    EXPECT_EQ(service_->state().status, IstStatus::failed);
    EXPECT_EQ(service_->state().stage, IstStage::idle);
}

TEST_F(IstServiceTest, ErrorHookDeassertFailed)
{
    init_from_file(config_path_);

    DoneCb assert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { assert_done = std::move(done); });

    DoneCb power_done;
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([&](DoneCb done) { power_done = std::move(done); });

    ItmDoneCb itm_done;
    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([&](const IstTestConfig&, const IstPlatformConfig&,
                      ItmDoneCb done,
                      ProgressCb) { itm_done = std::move(done); });

    DoneCb deassert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&, std::chrono::seconds) {
            deassert_done = std::move(done);
        });

    testing::internal::CaptureStderr();
    start_ist();
    assert_done(true);
    power_done(true);
    itm_done(0);
    io_.run();
    io_.restart();
    deassert_done(false);
    io_.run();
    io_.restart();
    std::string err = testing::internal::GetCapturedStderr();

    EXPECT_THAT(
        err, ::testing::HasSubstr(
                 "IST_ERROR: category=HOOK, reason=ist_boot_deassert_failed"));
}

TEST_F(IstServiceTest, ErrorHookResetFailed)
{
    init_from_file(config_path_);

    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([](const std::string&, const std::string&, DoneCb done,
                     const std::vector<std::string>&,
                     std::chrono::seconds) { done(true); });
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([](DoneCb done) { done(true); });
    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([](const IstTestConfig&, const IstPlatformConfig&,
                     ItmDoneCb done, ProgressCb) { done(0); });
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([](const std::string&, const std::string&, DoneCb done,
                     const std::vector<std::string>&,
                     std::chrono::seconds) { done(true); });

    DoneCb reset_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("resetSystem hook"), ::testing::_,
                          ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { reset_done = std::move(done); });

    testing::internal::CaptureStderr();
    ParamMap params;
    params["autoRebootOnComplete"] = true;
    start_ist(params);
    io_.run();
    io_.restart();
    reset_done(false);
    std::string err = testing::internal::GetCapturedStderr();

    EXPECT_THAT(err,
                ::testing::HasSubstr(
                    "IST_ERROR: category=HOOK, reason=reset_system_failed"));
}

TEST_F(IstServiceTest, ErrorHookResetNotFound)
{
    write_config(R"({
        "hookDirectory": ")" +
                 (tmp_dir_ / "hooks").string() + R"(",
        "hookPaths": {
            "istBootAssert": ")" +
                 (tmp_dir_ / "hooks/assert.sh").string() + R"(",
            "istBootDeassert": ")" +
                 (tmp_dir_ / "hooks/deassert.sh").string() + R"("
        },
        "storageConfig": {
            "vectorMountPath": ")" +
                 (tmp_dir_ / "vectors").string() + R"(",
            "vectorStoragePath": ")" +
                 (tmp_dir_ / "storage").string() + R"(",
            "resultStoragePath": ")" +
                 (tmp_dir_ / "results").string() + R"("
        },
        "softwareInventoryId": "IST_Vectors"
    })");
    init_from_file(config_path_);

    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([](const std::string&, const std::string&, DoneCb done,
                     const std::vector<std::string>&,
                     std::chrono::seconds) { done(true); });
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([](DoneCb done) { done(true); });
    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([](const IstTestConfig&, const IstPlatformConfig&,
                     ItmDoneCb done, ProgressCb) { done(0); });
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([](const std::string&, const std::string&, DoneCb done,
                     const std::vector<std::string>&,
                     std::chrono::seconds) { done(true); });

    testing::internal::CaptureStderr();
    ParamMap params;
    params["autoRebootOnComplete"] = true;
    start_ist(params);
    io_.run();
    io_.restart();
    std::string err = testing::internal::GetCapturedStderr();

    EXPECT_THAT(err,
                ::testing::HasSubstr(
                    "IST_ERROR: category=HOOK, reason=reset_system_not_found"));
}

TEST_F(IstServiceTest, ErrorHookCakBypassFailed)
{
    std::ofstream give_me_a_name(tmp_dir_ / "hooks" / "ist_cak_bypass.sh");
    init_from_file(config_path_);

    DoneCb assert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { assert_done = std::move(done); });

    DoneCb power_done;
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([&](DoneCb done) { power_done = std::move(done); });

    DoneCb cak_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("CAK bypass"), ::testing::_,
                          ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { cak_done = std::move(done); });

    DoneCb deassert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&, std::chrono::seconds) {
            deassert_done = std::move(done);
        });

    testing::internal::CaptureStderr();
    start_ist();
    assert_done(true);
    power_done(true);
    ASSERT_TRUE(cak_done);
    cak_done(false);
    io_.run();
    io_.restart();
    deassert_done(true);
    io_.run();
    io_.restart();
    std::string err = testing::internal::GetCapturedStderr();

    EXPECT_THAT(err, ::testing::HasSubstr(
                         "IST_ERROR: category=HOOK, reason=cak_bypass_failed"));
}

TEST_F(IstServiceTest, ErrorPowerCycleNotDetected)
{
    init_from_file(config_path_);

    DoneCb assert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { assert_done = std::move(done); });

    DoneCb power_done;
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([&](DoneCb done) { power_done = std::move(done); });

    DoneCb deassert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&, std::chrono::seconds) {
            deassert_done = std::move(done);
        });

    testing::internal::CaptureStderr();
    start_ist();
    assert_done(true);
    power_done(false);
    io_.run();
    io_.restart();
    deassert_done(true);
    io_.run();
    io_.restart();
    std::string err = testing::internal::GetCapturedStderr();

    EXPECT_THAT(err,
                ::testing::HasSubstr(
                    "IST_ERROR: category=POWER_CYCLE, reason=not_detected"));
}

TEST_F(IstServiceTest, ErrorItmExitCode)
{
    init_from_file(config_path_);

    DoneCb assert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { assert_done = std::move(done); });

    DoneCb power_done;
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([&](DoneCb done) { power_done = std::move(done); });

    ItmDoneCb itm_done;
    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([&](const IstTestConfig&, const IstPlatformConfig&,
                      ItmDoneCb done,
                      ProgressCb) { itm_done = std::move(done); });

    DoneCb deassert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&, std::chrono::seconds) {
            deassert_done = std::move(done);
        });

    testing::internal::CaptureStderr();
    start_ist();
    assert_done(true);
    power_done(true);
    itm_done(8);
    io_.run();
    io_.restart();
    deassert_done(true);
    io_.run();
    io_.restart();
    std::string err = testing::internal::GetCapturedStderr();

    EXPECT_THAT(err,
                ::testing::HasSubstr("IST_ERROR: category=ITM, exit_code=8"));
}

TEST_F(IstServiceTest, ErrorItmSwTimeout)
{
    init_from_file(config_path_);

    DoneCb assert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { assert_done = std::move(done); });

    DoneCb power_done;
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([&](DoneCb done) { power_done = std::move(done); });

    ItmDoneCb itm_done;
    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([&](const IstTestConfig&, const IstPlatformConfig&,
                      ItmDoneCb done,
                      ProgressCb) { itm_done = std::move(done); });

    DoneCb deassert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&, std::chrono::seconds) {
            deassert_done = std::move(done);
        });

    testing::internal::CaptureStderr();
    start_ist();
    assert_done(true);
    power_done(true);
    itm_done(itm_exit_sw_timeout);
    io_.run();
    io_.restart();
    deassert_done(true);
    io_.run();
    io_.restart();
    std::string err = testing::internal::GetCapturedStderr();

    EXPECT_THAT(err, ::testing::HasSubstr(
                         "IST_ERROR: category=ITM, reason=sw_timeout"));
}

TEST_F(IstServiceTest, ErrorSecuritySignatureFailed)
{
    init_from_file(config_path_);
    service_->set_signature_verifier(
        [](const IstPlatformConfig&, DoneCb cb) { cb(false); });

    testing::internal::CaptureStderr();
    start_ist();
    std::string err = testing::internal::GetCapturedStderr();

    EXPECT_THAT(err,
                ::testing::HasSubstr("IST_ERROR: category=SECURITY, "
                                     "reason=signature_verification_failed"));
    EXPECT_EQ(service_->state().status, IstStatus::failed);
}

TEST_F(IstServiceTest, ErrorDoubleFailureItmAndDeassert)
{
    init_from_file(config_path_);

    DoneCb assert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&,
                      std::chrono::seconds) { assert_done = std::move(done); });

    DoneCb power_done;
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([&](DoneCb done) { power_done = std::move(done); });

    ItmDoneCb itm_done;
    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([&](const IstTestConfig&, const IstPlatformConfig&,
                      ItmDoneCb done,
                      ProgressCb) { itm_done = std::move(done); });

    DoneCb deassert_done;
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([&](const std::string&, const std::string&, DoneCb done,
                      const std::vector<std::string>&, std::chrono::seconds) {
            deassert_done = std::move(done);
        });

    testing::internal::CaptureStderr();
    start_ist();
    assert_done(true);
    power_done(true);
    itm_done(8);
    io_.run();
    io_.restart();
    deassert_done(false);
    io_.run();
    io_.restart();
    std::string err = testing::internal::GetCapturedStderr();

    EXPECT_THAT(err,
                ::testing::HasSubstr("IST_ERROR: category=ITM, exit_code=8"));
    EXPECT_THAT(
        err, ::testing::HasSubstr(
                 "IST_ERROR: category=HOOK, reason=ist_boot_deassert_failed"));
}

TEST_F(IstServiceTest, NoErrorOnSuccessfulRun)
{
    init_from_file(config_path_);

    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([](const std::string&, const std::string&, DoneCb done,
                     const std::vector<std::string>&,
                     std::chrono::seconds) { done(true); });
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([](DoneCb done) { done(true); });
    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([](const IstTestConfig&, const IstPlatformConfig&,
                     ItmDoneCb done, ProgressCb) { done(0); });
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([](const std::string&, const std::string&, DoneCb done,
                     const std::vector<std::string>&,
                     std::chrono::seconds) { done(true); });

    testing::internal::CaptureStderr();
    start_ist();
    io_.run();
    io_.restart();
    std::string err = testing::internal::GetCapturedStderr();

    EXPECT_THAT(err, ::testing::Not(::testing::HasSubstr("IST_ERROR:")));
    EXPECT_EQ(service_->state().status, IstStatus::completed);
}

// The tool that reads the results tarball looks for IST_service.log and
// matches a line containing "IST_ERROR: category=<>, <key>=<>", so the name,
// the archive membership and the line's shape are all part of the contract.
TEST_F(IstServiceTest, CategorizedFailureReachesTheResultsTarball)
{
    init_from_file(config_path_);

    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootAssert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([](const std::string&, const std::string&, DoneCb done,
                     const std::vector<std::string>&,
                     std::chrono::seconds) { done(true); });
    EXPECT_CALL(*power_monitor_, async_wait_for_power_cycle(::testing::_))
        .WillOnce([](DoneCb done) { done(true); });
    EXPECT_CALL(*itm_runner_, async_run(::testing::_, ::testing::_,
                                        ::testing::_, ::testing::_))
        .WillOnce([](const IstTestConfig&, const IstPlatformConfig&,
                     ItmDoneCb done, ProgressCb) { done(0); });
    EXPECT_CALL(*hook_runner_,
                async_run(::testing::_, StrEq("istBootDeassert hook"),
                          ::testing::_, ::testing::_, ::testing::_))
        .WillOnce([](const std::string&, const std::string&, DoneCb done,
                     const std::vector<std::string>&,
                     std::chrono::seconds) { done(false); });

    start_ist();

    ASSERT_EQ(service_->state().status, IstStatus::failed);

    std::string log = read_from_results_tar("IST_service.log");
    EXPECT_THAT(log, ::testing::HasSubstr("IST_ERROR: category=HOOK, "
                                          "reason=ist_boot_deassert_failed"));
}

TEST_F(IstServiceTest, ServiceMessagesReachTheRunLogWithTimestamps)
{
    fs::path log_path = tmp_dir_ / "seam.log";
    LogFile log;
    ASSERT_TRUE(log.open(log_path));
    set_service_log(&log);

    log_to_results("ERR", "seam_error_line");
    log_to_results("INFO", "seam_info_line");

    set_service_log(nullptr);
    log.close();

    std::ifstream f(log_path);
    std::string content((std::istreambuf_iterator<char>(f)), {});

    EXPECT_THAT(content, ::testing::HasSubstr("ERR seam_error_line"));
    EXPECT_THAT(content, ::testing::HasSubstr("INFO seam_info_line"));
    EXPECT_THAT(content,
                ::testing::MatchesRegex(
                    R"((.|\n)*[0-9]{4}-[0-9]{2}-[0-9]{2} )"
                    R"([0-9]{2}:[0-9]{2}:[0-9]{2}\.[0-9]{3}Z(.|\n)*)"));
}

TEST_F(IstServiceTest, ServiceMessagesSurviveWithNoRunLog)
{
    set_service_log(nullptr);
    log_to_results("ERR", "no_log_attached");
}
