cmake_minimum_required(VERSION 3.22)
project(MauiKitShare VERSION 4.0.5 LANGUAGES CXX)

if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
    set(CMAKE_INSTALL_PREFIX "/usr" CACHE PATH "Install path prefix" FORCE)
endif()

set(CMAKE_INSTALL_DEFAULT_COMPONENT_NAME Share)

include(GNUInstallDirs)
include(CTest)
find_package(Qt6 REQUIRED COMPONENTS Core Network Qml WebSockets)
find_package(PkgConfig REQUIRED)
pkg_check_modules(Sodium REQUIRED IMPORTED_TARGET libsodium)

option(BUILD_SHARE_UI "Build the MauiKit share sheet" ON)
set(CMAKE_AUTOMOC ON)
set(QT_QML_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/qml")
set(SHARE_QML_INSTALL_DIR "${CMAKE_INSTALL_LIBDIR}/qt6/qml" CACHE STRING "QML import directory")

function(share_module target uri)
    string(REPLACE "." "/" module_path "${uri}")
    qt_add_qml_module(${target} SHARED
        URI ${uri}
        TYPEINFO "${target}.qmltypes"
        RESOURCE_PREFIX /qt/qml
        OUTPUT_DIRECTORY "${QT_QML_OUTPUT_DIRECTORY}/${module_path}"
        ${ARGN})
    add_library(MauiKit::${target} ALIAS ${target})
    set_target_properties(${target} PROPERTIES
        OUTPUT_NAME MauiKit${target}${PROJECT_VERSION_MAJOR}
        VERSION ${PROJECT_VERSION}
        SOVERSION ${PROJECT_VERSION_MAJOR}
        CXX_EXTENSIONS OFF)
    target_compile_features(${target} PUBLIC cxx_std_20)
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
    if(CMAKE_HOST_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$" AND NOT CMAKE_CROSSCOMPILING)
        target_compile_options(${target} PRIVATE -march=x86-64-v3)
    endif()

    install(TARGETS ${target} EXPORT MauiKitShareTargets)
    install(TARGETS ${target}plugin LIBRARY DESTINATION "${SHARE_QML_INSTALL_DIR}/${module_path}")
    install(FILES "${QT_QML_OUTPUT_DIRECTORY}/${module_path}/qmldir"
                  "${QT_QML_OUTPUT_DIRECTORY}/${module_path}/${target}.qmltypes"
            DESTINATION "${SHARE_QML_INSTALL_DIR}/${module_path}")
endfunction()

add_subdirectory(src/core)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    option(BUILD_SHARE_STORAGE "Build LAN storage sharing" ON)
    if(BUILD_SHARE_STORAGE)
        add_subdirectory(src/storage)
    endif()
endif()
if(BUILD_SHARE_UI)
    find_package(Qt6 REQUIRED COMPONENTS Gui Quick QuickControls2)
    add_subdirectory(src/sheet)
endif()

include(CMakePackageConfigHelpers)
set(package_name "MauiKitShare${PROJECT_VERSION_MAJOR}")
set(package_dir "${CMAKE_INSTALL_LIBDIR}/cmake/${package_name}")
set(version_file "${CMAKE_CURRENT_BINARY_DIR}/${package_name}ConfigVersion.cmake")
write_basic_package_version_file("${version_file}"
    VERSION "${PROJECT_VERSION}"
    COMPATIBILITY SameMajorVersion)
install(EXPORT MauiKitShareTargets NAMESPACE MauiKit:: DESTINATION ${package_dir})
install(FILES cmake/MauiKitShareConfig.cmake DESTINATION ${package_dir}
    RENAME "${package_name}Config.cmake")
install(FILES "${version_file}" DESTINATION ${package_dir})
add_custom_target(uninstall COMMAND "${CMAKE_COMMAND}" -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/uninstall.cmake")

if(BUILD_TESTING)
    find_package(Qt6 REQUIRED COMPONENTS Test)
    add_executable(protocoltest tests/protocoltest.cpp)
    target_link_libraries(protocoltest PRIVATE MauiKit::ShareCore Qt6::Test)
    add_test(NAME protocol COMMAND protocoltest)
    add_executable(cryptotest tests/cryptotest.cpp)
    target_compile_options(cryptotest PRIVATE -Wall -Wextra -Wpedantic)
    target_link_libraries(cryptotest PRIVATE MauiKit::ShareCore Qt6::Test PkgConfig::Sodium)
    add_test(NAME crypto COMMAND cryptotest)
    add_executable(transfertest tests/transfertest.cpp)
    target_compile_options(transfertest PRIVATE -Wall -Wextra -Wpedantic)
    target_link_libraries(transfertest PRIVATE MauiKit::ShareCore Qt6::Test)
    add_test(NAME transfer COMMAND transfertest)
    add_executable(lantest tests/lantest.cpp)
    target_compile_options(lantest PRIVATE -Wall -Wextra -Wpedantic)
    target_link_libraries(lantest PRIVATE MauiKit::ShareCore Qt6::Network Qt6::Test)
    add_test(NAME lan COMMAND lantest)
    add_executable(onlinetest tests/onlinetest.cpp)
    target_compile_options(onlinetest PRIVATE -Wall -Wextra -Wpedantic)
    target_link_libraries(onlinetest PRIVATE MauiKit::ShareCore Qt6::Network Qt6::WebSockets Qt6::Test)
    add_test(NAME online COMMAND onlinetest)
    add_executable(directqmltest tests/directqmltest.cpp)
    add_dependencies(directqmltest ShareCoreplugin)
    target_compile_options(directqmltest PRIVATE -Wall -Wextra -Wpedantic)
    target_link_libraries(directqmltest PRIVATE Qt6::Qml Qt6::Network Qt6::Test)
    add_test(NAME directqml COMMAND directqmltest)
    set_tests_properties(directqml PROPERTIES ENVIRONMENT "QML_IMPORT_PATH=${QT_QML_OUTPUT_DIRECTORY}")
    if(TARGET ShareStorage)
        add_executable(storagetest tests/storagetest.cpp)
        add_dependencies(storagetest ShareStorageplugin)
        target_compile_options(storagetest PRIVATE -Wall -Wextra -Wpedantic)
        target_link_libraries(storagetest PRIVATE MauiKit::ShareStorage Qt6::Test Qt6::Network PkgConfig::Sodium)
        add_test(NAME storage COMMAND storagetest)
        set_tests_properties(storage PROPERTIES ENVIRONMENT "QML_IMPORT_PATH=${QT_QML_OUTPUT_DIRECTORY}")
    endif()
    if(BUILD_SHARE_UI AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_executable(providertest tests/providertest.cpp)
        target_compile_options(providertest PRIVATE -Wall -Wextra -Wpedantic)
        target_link_libraries(providertest PRIVATE MauiKit::Share Qt6::Test)
        add_test(NAME providers COMMAND providertest)
        add_executable(sheetqmltest tests/sheetqmltest.cpp)
        add_dependencies(sheetqmltest Shareplugin ShareCoreplugin)
        target_compile_options(sheetqmltest PRIVATE -Wall -Wextra -Wpedantic)
        target_link_libraries(sheetqmltest PRIVATE Qt6::Quick Qt6::Test)
        add_test(NAME sheetqml COMMAND sheetqmltest)
        set_tests_properties(sheetqml PROPERTIES ENVIRONMENT
            "QML_IMPORT_PATH=${QT_QML_OUTPUT_DIRECTORY};QT_QPA_PLATFORM=offscreen;QT_QUICK_BACKEND=software")
    endif()
endif()
