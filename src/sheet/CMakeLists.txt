set_source_files_properties(qml/ShareSheet.qml PROPERTIES QT_RESOURCE_ALIAS ShareSheet.qml)
set_source_files_properties(qml/DirectSendView.qml PROPERTIES QT_RESOURCE_ALIAS DirectSendView.qml)
set_source_files_properties(qml/ActionBusyIndicator.qml PROPERTIES QT_RESOURCE_ALIAS ActionBusyIndicator.qml QT_QML_INTERNAL_TYPE TRUE)
set_source_files_properties(qml/ActionOperationLabel.qml PROPERTIES QT_RESOURCE_ALIAS ActionOperationLabel.qml QT_QML_INTERNAL_TYPE TRUE)
find_package(KF6CoreAddons REQUIRED)
include(GenerateExportHeader)
find_package(Git QUIET)
set(share_build_version "Stable/${PROJECT_VERSION}")
if(Git_FOUND AND EXISTS "${PROJECT_SOURCE_DIR}/.git")
    execute_process(COMMAND "${GIT_EXECUTABLE}" rev-parse --abbrev-ref HEAD
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" OUTPUT_VARIABLE branch OUTPUT_STRIP_TRAILING_WHITESPACE)
    execute_process(COMMAND "${GIT_EXECUTABLE}" rev-parse --short HEAD
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" OUTPUT_VARIABLE revision OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(branch AND revision)
        set(share_build_version "${branch}/${revision}")
    endif()
endif()

share_module(Share org.mauikit.share
    SOURCES share.h share.cpp moduleinfo.h moduleinfo.cpp linuxproviders_p.h linuxproviders.cpp
    QML_FILES qml/ShareSheet.qml qml/DirectSendView.qml
              qml/ActionBusyIndicator.qml qml/ActionOperationLabel.qml)
generate_export_header(Share)
target_compile_definitions(Share PRIVATE
    SHARE_VERSION_STRING="${PROJECT_VERSION}"
    SHARE_BUILD_VERSION="${share_build_version}")
target_include_directories(Share PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}>"
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/MauiKitShare>")
target_link_libraries(Share PUBLIC Qt6::Qml KF6::CoreAddons PRIVATE MauiKit::ShareCore Qt6::Network Qt6::Gui Qt6::Quick Qt6::QuickControls2)
install(FILES moduleinfo.h "${CMAKE_CURRENT_BINARY_DIR}/share_export.h"
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/MauiKit${PROJECT_VERSION_MAJOR}/Share)
install(FILES share.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/MauiKitShare)
include("${CMAKE_CURRENT_SOURCE_DIR}/../../translations/Translations.cmake" OPTIONAL)
