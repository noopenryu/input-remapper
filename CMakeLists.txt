cmake_minimum_required(VERSION 3.28)
project(ubuntu-mouse-remap VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(UMR_TUI "Build the TUI/CLI (mouse-remap)" ON)
option(UMR_TESTS "Build the Catch2 test suite" ON)
option(UMR_WERROR "Treat warnings as errors" ON)

add_library(umr_warnings INTERFACE)
target_compile_options(umr_warnings INTERFACE
    -Wall
    -Wextra
    -Wpedantic
    -Wconversion
    -Wshadow
    -fstack-protector-strong
    -D_FORTIFY_SOURCE=3
)
if(UMR_WERROR)
    target_compile_options(umr_warnings INTERFACE -Werror)
endif()
target_link_options(umr_warnings INTERFACE -Wl,-z,now -Wl,-z,relro)

find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBEVDEV REQUIRED IMPORTED_TARGET libevdev>=1.12)
pkg_check_modules(LIBUDEV REQUIRED IMPORTED_TARGET libudev>=249)
pkg_check_modules(LIBSYSTEMD REQUIRED IMPORTED_TARGET libsystemd>=249)
pkg_check_modules(YAML_CPP REQUIRED IMPORTED_TARGET yaml-cpp>=0.7)

if(UMR_TUI)
    find_package(ftxui REQUIRED)
endif()
if(UMR_TESTS)
    find_package(Catch2 3 REQUIRED)
endif()

add_library(umr_common STATIC
    src/common/logger.cpp
    src/common/key_codes.cpp
    src/common/config.cpp
    src/common/ipc_protocol.cpp
)
target_include_directories(umr_common PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(umr_common PUBLIC UMR_VERSION="${PROJECT_VERSION}")
target_link_libraries(umr_common
    PUBLIC
        PkgConfig::LIBEVDEV
        PkgConfig::YAML_CPP
    PRIVATE
        umr_warnings
)

add_library(umr_engine STATIC
    src/engine/remap_engine.cpp
)
target_include_directories(umr_engine PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(umr_engine
    PUBLIC
        umr_common
    PRIVATE
        umr_warnings
)

# Shared objects linked (not recompiled) by both executables and the tests,
# so test objects can never diverge from shipped objects (B11).
add_library(umr_ipc_server STATIC
    src/daemon/ipc_server.cpp
)
target_include_directories(umr_ipc_server PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(umr_ipc_server
    PUBLIC
        umr_common
    PRIVATE
        umr_warnings
)

add_library(umr_ipc_client STATIC
    src/tui/ipc_client.cpp
)
target_include_directories(umr_ipc_client PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(umr_ipc_client
    PUBLIC
        umr_common
    PRIVATE
        umr_warnings
)

add_library(umr_tui_model STATIC
    src/tui/tui_model.cpp
)
target_include_directories(umr_tui_model PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(umr_tui_model
    PUBLIC
        umr_common
    PRIVATE
        umr_warnings
)

add_library(umr_devices STATIC
    src/daemon/evdev_device.cpp
    src/daemon/uinput_device.cpp
    src/daemon/device_manager.cpp
)
target_include_directories(umr_devices PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(umr_devices
    PUBLIC
        umr_common
        umr_engine
    PRIVATE
        PkgConfig::LIBEVDEV
        umr_warnings
)

add_executable(mouse-remapd
    src/daemon/daemon_app.cpp
    src/daemon/main.cpp
)
target_link_libraries(mouse-remapd
    PRIVATE
        umr_common
        umr_engine
        umr_devices
        umr_ipc_server
        PkgConfig::LIBEVDEV
        PkgConfig::LIBUDEV
        PkgConfig::LIBSYSTEMD
        umr_warnings
)

if(UMR_TUI)
    add_executable(mouse-remap
        src/tui/tui_app.cpp
        src/tui/cli.cpp
        src/tui/main.cpp
    )
    target_link_libraries(mouse-remap
        PRIVATE
            umr_common
            umr_ipc_client
            umr_tui_model
            ftxui::screen
            ftxui::dom
            ftxui::component
            umr_warnings
    )
endif()

if(UMR_TESTS)
    enable_testing()
    add_executable(umr_tests
        tests/test_key_codes.cpp
        tests/test_config.cpp
        tests/test_remap_engine.cpp
        tests/test_ipc_protocol.cpp
        tests/test_ipc_stream.cpp
        tests/test_tui_model.cpp
    )
    target_link_libraries(umr_tests
        PRIVATE
            umr_common
            umr_engine
            umr_devices
            umr_ipc_server
            umr_ipc_client
            umr_tui_model
            Catch2::Catch2WithMain
            umr_warnings
    )

    include(Catch)
    catch_discover_tests(umr_tests)
endif()

include(GNUInstallDirs)
# The unit's ExecStart must name the directory the package actually installs
# to. CPack packages install to /usr (CPACK_PACKAGING_INSTALL_PREFIX below);
# builds that install elsewhere should pass -DUMR_UNIT_BINDIR=... (B6).
set(UMR_UNIT_BINDIR "${CMAKE_INSTALL_FULL_BINDIR}" CACHE PATH
    "Directory baked into the systemd unit's ExecStart")
configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/packaging/mouse-remapd.service.in
    ${CMAKE_CURRENT_BINARY_DIR}/mouse-remapd.service
    @ONLY
)

install(TARGETS mouse-remapd
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
if(UMR_TUI)
    install(TARGETS mouse-remap
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    )
endif()
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/mouse-remapd.service
    DESTINATION lib/systemd/system
)
install(FILES packaging/99-ubuntu-mouse-remap.rules
    DESTINATION lib/udev/rules.d
)
install(FILES packaging/99-ubuntu-mouse-remap-modules.conf
    DESTINATION lib/modules-load.d
    RENAME ubuntu-mouse-remap.conf
)
install(FILES config/example.yaml
    DESTINATION ${CMAKE_INSTALL_DATADIR}/ubuntu-mouse-remap
)

set(UMR_DEB_REVISION "1" CACHE STRING "Debian package revision")

set(CPACK_GENERATOR "DEB")
set(CPACK_PACKAGE_NAME "ubuntu-mouse-remap")
set(CPACK_PACKAGE_VENDOR "ubuntu-mouse-remap")
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
set(CPACK_PACKAGE_CONTACT "noopenryu <noopenryu@users.noreply.github.com>")
set(CPACK_PACKAGE_HOMEPAGE_URL "https://github.com/noopenryu/ubuntu-mouse-remap")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Kernel-level evdev/uinput mouse and input remapper daemon & TUI")
set(CPACK_PACKAGE_DESCRIPTION
    "High-performance kernel-level (evdev/uinput) input remapping daemon (mouse-remapd)
and interactive Terminal UI / CLI (mouse-remap) for Ubuntu 26.04+ on Wayland.
Supports simultaneous multi-device remapping, USB/Bluetooth hotplug, and
mouse-button/key to key/combination mappings."
)
set(CPACK_PACKAGING_INSTALL_PREFIX "/usr")
set(CPACK_STRIP_FILES ON)
set(CPACK_DEBIAN_PACKAGE_RELEASE "${UMR_DEB_REVISION}")
set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)
set(CPACK_DEBIAN_PACKAGE_SECTION "utils")
set(CPACK_DEBIAN_PACKAGE_PRIORITY "optional")
set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
set(CPACK_DEBIAN_PACKAGE_DEPENDS "systemd, udev, procps")
set(CPACK_DEBIAN_PACKAGE_CONTROL_EXTRA
    "${CMAKE_CURRENT_SOURCE_DIR}/packaging/debian/postinst;${CMAKE_CURRENT_SOURCE_DIR}/packaging/debian/prerm;${CMAKE_CURRENT_SOURCE_DIR}/packaging/debian/postrm"
)

include(CPack)
