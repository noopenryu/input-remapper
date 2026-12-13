cmake_minimum_required(VERSION 3.28)
project(input-remapper VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(INPUT_REMAPPER_TUI "Build the TUI/CLI (input-remapper)" ON)
option(INPUT_REMAPPER_TESTS "Build the Catch2 test suite" ON)
option(INPUT_REMAPPER_WERROR "Treat warnings as errors" ON)

add_library(input_remapper_warnings INTERFACE)
target_compile_options(input_remapper_warnings INTERFACE
    -Wall
    -Wextra
    -Wpedantic
    -Wconversion
    -Wshadow
    -fstack-protector-strong
    -D_FORTIFY_SOURCE=3
)
if(INPUT_REMAPPER_WERROR)
    target_compile_options(input_remapper_warnings INTERFACE -Werror)
endif()
target_link_options(input_remapper_warnings INTERFACE -Wl,-z,now -Wl,-z,relro)

find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBEVDEV REQUIRED IMPORTED_TARGET libevdev>=1.12)
pkg_check_modules(LIBUDEV REQUIRED IMPORTED_TARGET libudev>=249)
pkg_check_modules(LIBSYSTEMD REQUIRED IMPORTED_TARGET libsystemd>=249)
pkg_check_modules(YAML_CPP REQUIRED IMPORTED_TARGET yaml-cpp>=0.7)

if(INPUT_REMAPPER_TUI)
    find_package(ftxui REQUIRED)
endif()
if(INPUT_REMAPPER_TESTS)
    find_package(Catch2 3 REQUIRED)
endif()

add_library(input_remapper_common STATIC
    src/common/logger.cpp
    src/common/key_codes.cpp
    src/common/config.cpp
    src/common/ipc_protocol.cpp
)
target_include_directories(input_remapper_common PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(input_remapper_common PUBLIC INPUT_REMAPPER_VERSION="${PROJECT_VERSION}")
target_link_libraries(input_remapper_common
    PUBLIC
        PkgConfig::LIBEVDEV
        PkgConfig::YAML_CPP
    PRIVATE
        input_remapper_warnings
)

add_library(input_remapper_engine STATIC
    src/engine/remap_engine.cpp
)
target_include_directories(input_remapper_engine PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(input_remapper_engine
    PUBLIC
        input_remapper_common
    PRIVATE
        input_remapper_warnings
)

# Shared objects linked (not recompiled) by both executables and the tests,
# so test objects can never diverge from shipped objects (B11).
add_library(input_remapper_ipc_server STATIC
    src/daemon/ipc_server.cpp
)
target_include_directories(input_remapper_ipc_server PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(input_remapper_ipc_server
    PUBLIC
        input_remapper_common
    PRIVATE
        input_remapper_warnings
)

add_library(input_remapper_ipc_client STATIC
    src/tui/ipc_client.cpp
)
target_include_directories(input_remapper_ipc_client PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(input_remapper_ipc_client
    PUBLIC
        input_remapper_common
    PRIVATE
        input_remapper_warnings
)

add_library(input_remapper_tui_model STATIC
    src/tui/tui_model.cpp
)
target_include_directories(input_remapper_tui_model PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(input_remapper_tui_model
    PUBLIC
        input_remapper_common
    PRIVATE
        input_remapper_warnings
)

add_library(input_remapper_devices STATIC
    src/daemon/evdev_device.cpp
    src/daemon/uinput_device.cpp
    src/daemon/device_manager.cpp
)
target_include_directories(input_remapper_devices PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(input_remapper_devices
    PUBLIC
        input_remapper_common
        input_remapper_engine
    PRIVATE
        PkgConfig::LIBEVDEV
        input_remapper_warnings
)

add_executable(input-remapperd
    src/daemon/daemon_app.cpp
    src/daemon/main.cpp
)
target_link_libraries(input-remapperd
    PRIVATE
        input_remapper_common
        input_remapper_engine
        input_remapper_devices
        input_remapper_ipc_server
        PkgConfig::LIBEVDEV
        PkgConfig::LIBUDEV
        PkgConfig::LIBSYSTEMD
        input_remapper_warnings
)

if(INPUT_REMAPPER_TUI)
    add_executable(input-remapper
        src/tui/tui_app.cpp
        src/tui/cli.cpp
        src/tui/main.cpp
    )
    target_link_libraries(input-remapper
        PRIVATE
            input_remapper_common
            input_remapper_ipc_client
            input_remapper_tui_model
            ftxui::screen
            ftxui::dom
            ftxui::component
            input_remapper_warnings
    )
endif()

if(INPUT_REMAPPER_TESTS)
    enable_testing()
    add_executable(input_remapper_tests
        tests/test_key_codes.cpp
        tests/test_config.cpp
        tests/test_remap_engine.cpp
        tests/test_ipc_protocol.cpp
        tests/test_ipc_stream.cpp
        tests/test_tui_model.cpp
    )
    target_link_libraries(input_remapper_tests
        PRIVATE
            input_remapper_common
            input_remapper_engine
            input_remapper_devices
            input_remapper_ipc_server
            input_remapper_ipc_client
            input_remapper_tui_model
            Catch2::Catch2WithMain
            input_remapper_warnings
    )

    include(Catch)
    catch_discover_tests(input_remapper_tests)
endif()

include(GNUInstallDirs)
# The unit's ExecStart must name the directory the package actually installs
# to. CPack packages install to /usr (CPACK_PACKAGING_INSTALL_PREFIX below);
# builds that install elsewhere should pass -DINPUT_REMAPPER_UNIT_BINDIR=... (B6).
set(INPUT_REMAPPER_UNIT_BINDIR "${CMAKE_INSTALL_FULL_BINDIR}" CACHE PATH
    "Directory baked into the systemd unit's ExecStart")
configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/packaging/input-remapperd.service.in
    ${CMAKE_CURRENT_BINARY_DIR}/input-remapperd.service
    @ONLY
)

install(TARGETS input-remapperd
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
if(INPUT_REMAPPER_TUI)
    install(TARGETS input-remapper
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    )
endif()
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/input-remapperd.service
    DESTINATION lib/systemd/system
)
install(FILES packaging/99-input-remapper.rules
    DESTINATION lib/udev/rules.d
)
install(FILES packaging/99-input-remapper-modules.conf
    DESTINATION lib/modules-load.d
    RENAME input-remapper.conf
)
install(FILES config/example.yaml
    DESTINATION ${CMAKE_INSTALL_DATADIR}/input-remapper
)

set(INPUT_REMAPPER_DEB_REVISION "1" CACHE STRING "Debian package revision")

set(CPACK_GENERATOR "DEB")
# Distinct from Ubuntu's unrelated Python/GTK `input-remapper` package so
# `apt upgrade` never replaces our local package with Ubuntu's.
set(CPACK_PACKAGE_NAME "input-remapper-cpp")
set(CPACK_PACKAGE_VENDOR "input-remapper")
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
set(CPACK_PACKAGE_CONTACT "noopenryu <noopenryu@users.noreply.github.com>")
set(CPACK_PACKAGE_HOMEPAGE_URL "https://github.com/noopenryu/input-remapper")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Kernel-level evdev/uinput mouse and input remapper daemon & TUI")
set(CPACK_PACKAGE_DESCRIPTION
    "High-performance kernel-level (evdev/uinput) input remapping daemon (input-remapperd)
and interactive Terminal UI / CLI (input-remapper) for Ubuntu 26.04+ on Wayland.
Supports simultaneous multi-device remapping, USB/Bluetooth hotplug, and
mouse-button/key to key/combination mappings."
)
set(CPACK_PACKAGING_INSTALL_PREFIX "/usr")
set(CPACK_STRIP_FILES ON)
set(CPACK_DEBIAN_PACKAGE_RELEASE "${INPUT_REMAPPER_DEB_REVISION}")
set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)
set(CPACK_DEBIAN_PACKAGE_SECTION "utils")
set(CPACK_DEBIAN_PACKAGE_PRIORITY "optional")
set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
set(CPACK_DEBIAN_PACKAGE_DEPENDS "systemd, udev, procps")
set(CPACK_DEBIAN_PACKAGE_CONFLICTS "input-remapper")
set(CPACK_DEBIAN_PACKAGE_CONTROL_EXTRA
    "${CMAKE_CURRENT_SOURCE_DIR}/packaging/debian/postinst;${CMAKE_CURRENT_SOURCE_DIR}/packaging/debian/prerm;${CMAKE_CURRENT_SOURCE_DIR}/packaging/debian/postrm"
)

include(CPack)
