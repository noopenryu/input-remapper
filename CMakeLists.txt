cmake_minimum_required(VERSION 3.28)
project(ubuntu-mouse-remap VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(umr_warnings INTERFACE)
target_compile_options(umr_warnings INTERFACE
    -Wall
    -Wextra
    -Wpedantic
    -Wconversion
    -Wshadow
)

find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBEVDEV REQUIRED IMPORTED_TARGET libevdev)
pkg_check_modules(LIBUDEV REQUIRED IMPORTED_TARGET libudev)
pkg_check_modules(LIBSYSTEMD REQUIRED IMPORTED_TARGET libsystemd)
pkg_check_modules(YAML_CPP REQUIRED IMPORTED_TARGET yaml-cpp)

find_package(ftxui REQUIRED)
find_package(Catch2 3 REQUIRED)

add_library(umr_common STATIC
    src/common/logger.cpp
    src/common/key_codes.cpp
    src/common/config.cpp
    src/common/ipc_protocol.cpp
)
target_include_directories(umr_common PUBLIC ${CMAKE_SOURCE_DIR}/src)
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

add_executable(mouse-remapd
    src/daemon/evdev_device.cpp
    src/daemon/uinput_device.cpp
    src/daemon/device_manager.cpp
    src/daemon/ipc_server.cpp
    src/daemon/daemon_app.cpp
    src/daemon/main.cpp
)
target_link_libraries(mouse-remapd
    PRIVATE
        umr_common
        umr_engine
        PkgConfig::LIBEVDEV
        PkgConfig::LIBUDEV
        PkgConfig::LIBSYSTEMD
        umr_warnings
)

add_executable(mouse-remap
    src/tui/ipc_client.cpp
    src/tui/tui_model.cpp
    src/tui/tui_app.cpp
    src/tui/cli.cpp
    src/tui/main.cpp
)
target_link_libraries(mouse-remap
    PRIVATE
        umr_common
        ftxui::screen
        ftxui::dom
        ftxui::component
        umr_warnings
)

enable_testing()
add_executable(umr_tests
    src/tui/ipc_client.cpp
    src/tui/tui_model.cpp
    src/daemon/ipc_server.cpp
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
        Catch2::Catch2WithMain
        umr_warnings
)

include(Catch)
catch_discover_tests(umr_tests)

include(GNUInstallDirs)
configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/packaging/mouse-remapd.service.in
    ${CMAKE_CURRENT_BINARY_DIR}/mouse-remapd.service
    @ONLY
)

install(TARGETS mouse-remapd mouse-remap
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/mouse-remapd.service
    DESTINATION lib/systemd/system
)
install(FILES packaging/99-ubuntu-mouse-remap.rules
    DESTINATION lib/udev/rules.d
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
set(CPACK_DEBIAN_PACKAGE_DEPENDS "systemd, udev")
set(CPACK_DEBIAN_PACKAGE_CONTROL_EXTRA
    "${CMAKE_CURRENT_SOURCE_DIR}/packaging/debian/postinst;${CMAKE_CURRENT_SOURCE_DIR}/packaging/debian/prerm;${CMAKE_CURRENT_SOURCE_DIR}/packaging/debian/postrm"
)

include(CPack)
