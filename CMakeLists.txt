cmake_minimum_required(VERSION 3.21)
project(mailien VERSION 0.6.2 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(Qt6 REQUIRED COMPONENTS Core Gui Network Qml Quick QuickControls2 DBus Svg WebEngineQuick Test)
find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBSECRET REQUIRED IMPORTED_TARGET libsecret-1)
pkg_check_modules(SQLITE3 REQUIRED IMPORTED_TARGET sqlite3)
pkg_check_modules(LIBSODIUM REQUIRED IMPORTED_TARGET libsodium)
pkg_check_modules(ZLIB REQUIRED IMPORTED_TARGET zlib)

# Everything but main.cpp, shared by the app and the tests, so each source
# compiles once and a new file in src/ needs no line here.
file(GLOB mailien_sources CONFIGURE_DEPENDS src/*.cpp src/*.h)
list(REMOVE_ITEM mailien_sources ${CMAKE_SOURCE_DIR}/src/main.cpp)
add_library(mailien_core STATIC ${mailien_sources})
target_include_directories(mailien_core PUBLIC src)
target_compile_definitions(mailien_core PUBLIC MAILIEN_VERSION="${PROJECT_VERSION}")
target_link_libraries(mailien_core PUBLIC
  Qt6::Core Qt6::Gui Qt6::Network Qt6::Qml Qt6::Quick Qt6::QuickControls2 Qt6::DBus Qt6::Svg Qt6::WebEngineQuick
  PkgConfig::LIBSECRET PkgConfig::SQLITE3 PkgConfig::LIBSODIUM PkgConfig::ZLIB)
target_compile_options(mailien_core PUBLIC -Wall -Wextra)

add_executable(mailien src/main.cpp src/resources.qrc)
target_link_libraries(mailien PRIVATE mailien_core)

# The tests load the real Main.qml, so they carry the resources too.
enable_testing()
add_executable(mailien_tests tests/mailien_tests.cpp src/resources.qrc)
target_link_libraries(mailien_tests PRIVATE mailien_core Qt6::Test)
add_test(NAME mailien_tests COMMAND mailien_tests)
set_tests_properties(mailien_tests PROPERTIES ENVIRONMENT QT_QPA_PLATFORM=offscreen)

add_executable(mailien_cloud_tests tests/cloud_tests.cpp)
target_link_libraries(mailien_cloud_tests PRIVATE mailien_core Qt6::Test)
add_test(NAME mailien_cloud_tests COMMAND mailien_cloud_tests)
set_tests_properties(mailien_cloud_tests PROPERTIES ENVIRONMENT QT_QPA_PLATFORM=offscreen)

# `cmake --install build --prefix ~/.local` puts the app in the launcher
# before it is packaged; a package installs the same files under /usr.
include(GNUInstallDirs)
install(TARGETS mailien RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES share/mailien.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
install(DIRECTORY share/icons/hicolor DESTINATION ${CMAKE_INSTALL_DATADIR}/icons)
install(FILES LICENSE DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/mailien)
