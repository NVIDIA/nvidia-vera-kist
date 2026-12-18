# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
# http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

project(
    'nvidia-vera-kist',
    ['cpp', 'c'],
    meson_version: '>=1.3.0',
    default_options: [
        'cpp_std=c++23',
        'c_std=gnu18',
        'werror=true',
        'warning_level=3',
        'buildtype=debugoptimized',
        # note: This is allowed in certain contexts, but provides binary size
        # improvements for applications that don't require rtti
        'cpp_rtti=false',
        'b_lto=true',
    ],
    license: 'Apache-2.0',
    version: '0.1',
)

# Validate the c++ Standard
if get_option('cpp_std') != 'c++23'
    error('This project requires c++23 support')
endif

# -Wno-error=overflow: libarchive 3.8.6 archive_string.c assigns values >127 to
# char[]. GCC 15 treats this as an error under -Werror. The CI passes
# -Dwerror=true on the command line which overrides subproject default_options,
# so we must suppress this globally for C code.
add_global_arguments(
    ['-Wno-gnu-zero-variadic-macro-arguments', '-Wno-error=overflow'],
    language: 'c',
)

# Prefer system Boost (for Yocto/OpenBMC and normal distros)
boost_deps = []

boost_sys = dependency(
    'boost',
    version: '>=1.87.0',
    modules: ['process'],
    required: false,
    include_type: 'system',
)
if boost_sys.found()
    boost_deps += boost_sys
else
    # Standalone/non-cross build: fall back to Boost subproject via wrap
    cmake = import('cmake')
    opt = cmake.subproject_options()
    opt.set_override_option('werror', 'false')
    opt.add_cmake_defines(
        {
            'BOOST_INCLUDE_LIBRARIES': 'asio;callable_traits;container;headers;process',
            'BUILD_SHARED_LIBS': 'OFF',
        },
    )

    boost_sp = cmake.subproject('boost', required: true, options: opt)
    boost_deps += [
        boost_sp.dependency('boost_asio').as_system(),
        boost_sp.dependency('boost_callable_traits').as_system(),
        boost_sp.dependency('boost_container').as_system(),
        boost_sp.dependency('boost_headers').as_system(),
        boost_sp.dependency('boost_process').as_system(),
    ]
endif
boost = boost_deps

kist_arch_subdir = get_option('kist_arch_subdir')

add_project_arguments(
    '-DBOOST_ASIO_DISABLE_THREADS',
    '-DBOOST_NO_RTTI',
    '-DBOOST_NO_TYPEID',
    '-DSDBUSPLUS_DISABLE_BOOST_COROUTINES',
    '-DKIST_ARCH_SUBDIR="' + kist_arch_subdir + '"',
    language: 'cpp',
)


systemd = dependency('systemd')
sdbusplus = dependency('sdbusplus', required: false, include_type: 'system')
if not sdbusplus.found()
    sdbusplus_proj = subproject('sdbusplus', required: true)
    sdbusplus = sdbusplus_proj.get_variable('sdbusplus_dep')
    sdbusplus = sdbusplus.as_system('system')
endif

phosphor_logging_dep = dependency(
    'phosphor-logging',
    required: false,
    include_type: 'system',
)
if not phosphor_logging_dep.found()
    phosphor_logging_proj = subproject('phosphor-logging', required: true)
    phosphor_logging_dep = phosphor_logging_proj.get_variable(
        'phosphor_logging_dep',
    )
endif

systemd_system_unit_dir = systemd.get_variable(pkgconfig: 'systemdsystemunitdir')

ist_marker_dir = get_option('libexecdir') / meson.project_name()
ist_marker_path = get_option('prefix') / ist_marker_dir / 'ist-marker'

systemd_unit_configuration = configuration_data()
systemd_unit_configuration.set('INSTALL_PREFIX', get_option('prefix'))
systemd_unit_configuration.set('IST_MARKER', ist_marker_path)

configure_file(
    input: 'com.nvidia.vera.ist.service',
    output: 'com.nvidia.vera.ist.service',
    configuration: systemd_unit_configuration,
    install_dir: systemd_system_unit_dir,
    install: true,
)

# IST error markers of hardware conditions (ist-marker): the platform's GPIO
# monitor starts these on the edges of the line, with the marker name as the
# instance.
foreach unit : ['ist-marker-assert@.service', 'ist-marker-deassert@.service']
    configure_file(
        input: unit,
        output: unit,
        configuration: systemd_unit_configuration,
        install_dir: systemd_system_unit_dir,
        install: true,
    )
endforeach

nlohmann_json_dep = dependency(
    'nlohmann_json',
    required: false,
    include_type: 'system',
)
if not nlohmann_json_dep.found()
    nlohmann_json_proj = subproject('nlohmann_json', required: true)
    nlohmann_json_dep = nlohmann_json_proj.get_variable('nlohmann_json_dep')
endif

libcrypto_dep = dependency('libcrypto', required: true, include_type: 'system')

libarchive_dep = dependency(
    'libarchive',
    required: false,
    include_type: 'system',
)
if not libarchive_dep.found()
    # Disable werror and tests for this third-party subproject.
    # werror=false: GCC 15 flags several issues in libarchive 3.8.6
    #   (overflow in archive_string.c, unused-result in test_main.c).
    #   Note: CI's -Dwerror=true overrides this, so the overflow case
    #   is also handled via -Wno-error=overflow in add_global_arguments.
    # tests=disabled: we don't need libarchive's own test suite, and it
    #   has additional GCC 15 warnings (unused-result on setegid/seteuid).
    libarchive_proj = subproject(
        'libarchive',
        required: true,
        default_options: ['werror=false', 'tests=disabled'],
    )
    libarchive_dep = libarchive_proj.get_variable('libarchive_dep')
endif

# Shared-memory telemetry, so IST vector state reaches the HealthMetrics
# metric report. Optional so standalone builds work without the internal
# nvidia-tal package; product builds get it via the recipe's DEPENDS.
nvidia_tal_dep = dependency(
    'nvidia-tal',
    required: false,
    include_type: 'system',
)
if nvidia_tal_dep.found()
    add_project_arguments('-DNVIDIA_SHMEM', language: 'cpp')
endif

# tal.hpp drags in boost::interprocess, whose segment_manager templates call
# typeid, so it cannot build under the project-wide -fno-rtti. Confined to its
# own target to keep RTTI out of the rest of the binary.
ist_shm_a = static_library(
    'ist_shm_a',
    'src/shm_telemetry.cpp',
    dependencies: [nvidia_tal_dep, phosphor_logging_dep],
    include_directories: 'include',
    cpp_args: ['-frtti'],
)

ist_app_a = static_library(
    'ist_app_a',
    'src/ist_app.cpp',
    'src/vector_manager.cpp',
    'src/ist_results.cpp',
    'src/hook_runner.cpp',
    'src/host_power_monitor.cpp',
    'src/itm_runner.cpp',
    'src/dbus_state_publisher.cpp',
    'src/signature_verify.cpp',
    dependencies: [
        boost,
        sdbusplus,
        nlohmann_json_dep,
        libarchive_dep,
        libcrypto_dep,
        phosphor_logging_dep,
    ],
    include_directories: 'include',
    link_with: [ist_shm_a],
)

executable(
    'ist',
    'src/ist_main.cpp',
    dependencies: [
        boost,
        sdbusplus,
        nlohmann_json_dep,
        libarchive_dep,
        phosphor_logging_dep,
    ],
    include_directories: 'include',
    install: true,
    link_with: [ist_app_a],
)

executable(
    'ist-marker',
    'src/ist_marker_main.cpp',
    'src/ist_marker.cpp',
    dependencies: [boost, sdbusplus, phosphor_logging_dep],
    include_directories: 'include',
    install: true,
    install_dir: ist_marker_dir,
)

# The hooks read the board's facts from entity-manager. platform_cfg.json
# goes with them because tegra MODS also reads its storage paths.
if get_option('hooks').enabled()
    install_data(
        'platform_cfg.json',
        install_dir: get_option('sysconfdir') / 'ist',
    )
    hook_install_dir = get_option('datadir') / 'ist' / 'hooks'
    install_data(
        'hooks/ist_boot_enable.sh',
        'hooks/ist_boot_disable.sh',
        'hooks/ist_sys_rst.sh',
        'hooks/ist_check_error.sh',
        'hooks/ist_cak_bypass.sh',
        install_dir: hook_install_dir,
        install_mode: 'rwxr-xr-x',
    )
    configure_file(
        input: 'hooks/ist_marker.sh',
        output: 'ist_marker.sh',
        configuration: systemd_unit_configuration,
        install_dir: hook_install_dir,
        install_mode: 'rwxr-xr-x',
        install: true,
    )
    install_data(
        'hooks/ist_hook.sh',
        'hooks/ist_cpu_reset.sh',
        'hooks/ist_cak_common.sh',
        'hooks/ist_mctp_common.sh',
        'hooks/ist_em.sh',
        install_dir: hook_install_dir,
        install_mode: 'rw-r--r--',
    )
endif

if get_option('tests').enabled()
    gtest_dep = dependency(
        'gtest',
        main: true,
        disabler: true,
        required: false,
        include_type: 'system',
    )
    gmock_dep = dependency(
        'gmock',
        disabler: true,
        required: false,
        include_type: 'system',
    )
    if not gtest_dep.found() or not gmock_dep.found()
        gtest_proj = import('cmake').subproject('gtest', required: false)
        if gtest_proj.found()
            gtest_dep = declare_dependency(
                dependencies: [
                    dependency('threads'),
                    gtest_proj.dependency('gtest'),
                    gtest_proj.dependency('gtest_main'),
                ],
            )
            gmock_dep = gtest_proj.dependency('gmock')
        else
            assert(
                not get_option('tests').enabled(),
                'Googletest is required if tests are enabled',
            )
        endif
    endif

    ist_app_test = executable(
        'ist-app-test',
        'test/ist_app_test.cpp',
        dependencies: [
            boost,
            sdbusplus,
            nlohmann_json_dep,
            phosphor_logging_dep,
            libarchive_dep,
            gmock_dep,
            gtest_dep,
        ],
        include_directories: ['include'],
        link_with: [ist_app_a],
    )

    # lg2 picks its output sink during static init, so the variable has to be
    # in the environment rather than set from a test body. Without it lg2 goes
    # only to journald and the assertions on service messages see nothing.
    test(
        'ist_app_test',
        ist_app_test,
        protocol: 'gtest',
        env: {'LG2_FORCE_STDERR': '1'},
    )

    hook_runner_test = executable(
        'hook-runner-test',
        'test/hook_runner_test.cpp',
        cpp_args: [
            '-DIST_HOOKS_DIR="' + meson.project_source_root() / 'hooks' + '"',
        ],
        dependencies: [
            boost,
            sdbusplus,
            nlohmann_json_dep,
            phosphor_logging_dep,
            gtest_dep,
        ],
        include_directories: ['include'],
        link_with: [ist_app_a],
    )

    test('hook_runner_test', hook_runner_test, protocol: 'gtest', timeout: 60)

    ist_marker_test = executable(
        'ist-marker-test',
        'test/ist_marker_test.cpp',
        'src/ist_marker.cpp',
        dependencies: [phosphor_logging_dep, gtest_dep],
        include_directories: ['include'],
    )

    test('ist_marker_test', ist_marker_test, protocol: 'gtest')

    itm_runner_test = executable(
        'itm-runner-test',
        'test/itm_runner_test.cpp',
        dependencies: [
            boost,
            sdbusplus,
            nlohmann_json_dep,
            phosphor_logging_dep,
            gtest_dep,
        ],
        include_directories: ['include'],
        link_with: [ist_app_a],
    )

    test('itm_runner_test', itm_runner_test, protocol: 'gtest', timeout: 60)

    signature_verify_test = executable(
        'signature-verify-test',
        'test/signature_verify_test.cpp',
        dependencies: [
            boost,
            sdbusplus,
            nlohmann_json_dep,
            libcrypto_dep,
            phosphor_logging_dep,
            gtest_dep,
        ],
        include_directories: ['include'],
        link_with: [ist_app_a],
    )

    test('signature_verify_test', signature_verify_test, protocol: 'gtest')
endif
