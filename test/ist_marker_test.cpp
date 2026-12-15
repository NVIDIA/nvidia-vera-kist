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
#include <unistd.h>

#include <ist_marker.hpp>

#include <filesystem>
#include <fstream>
#include <string>

#include <gtest/gtest.h>

namespace fs = std::filesystem;

class IstMarkerTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        dir = fs::temp_directory_path() /
              ("ist_marker_test_" + std::to_string(::getpid()));
        fs::remove_all(dir);
    }
    void TearDown() override
    {
        fs::remove_all(dir);
    }
    std::string read(const std::string& name)
    {
        std::ifstream in(dir / name);
        std::string line;
        std::getline(in, line);
        return line;
    }
    fs::path dir;
};

TEST_F(IstMarkerTest, AssertCreatesDirAndMarker)
{
    EXPECT_TRUE(ist_marker_assert(dir, "BRD0_PWR_BRAKE"));
    EXPECT_EQ(read("BRD0_PWR_BRAKE"), "asserted");
}

TEST_F(IstMarkerTest, DeassertWithoutMarkerDoesNothing)
{
    EXPECT_TRUE(ist_marker_deassert(dir, "BRD0_PWR_BRAKE", false));
    EXPECT_FALSE(fs::exists(dir / "BRD0_PWR_BRAKE"));
}

TEST_F(IstMarkerTest, DeassertWhenIdleRemoves)
{
    ASSERT_TRUE(ist_marker_assert(dir, "BRD0_PWR_BRAKE"));
    EXPECT_TRUE(ist_marker_deassert(dir, "BRD0_PWR_BRAKE", false));
    EXPECT_FALSE(fs::exists(dir / "BRD0_PWR_BRAKE"));
}

TEST_F(IstMarkerTest, DeassertDuringRunKeepsDeasserted)
{
    ASSERT_TRUE(ist_marker_assert(dir, "BRD0_PWR_BRAKE"));
    EXPECT_TRUE(ist_marker_deassert(dir, "BRD0_PWR_BRAKE", true));
    EXPECT_EQ(read("BRD0_PWR_BRAKE"), "deasserted");
}

TEST_F(IstMarkerTest, DeassertStateUnknownKeepsDeasserted)
{
    ASSERT_TRUE(ist_marker_assert(dir, "BRD0_PWR_BRAKE"));
    EXPECT_TRUE(ist_marker_deassert(dir, "BRD0_PWR_BRAKE", std::nullopt));
    EXPECT_EQ(read("BRD0_PWR_BRAKE"), "deasserted");
}
