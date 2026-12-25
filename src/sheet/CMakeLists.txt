set_source_files_properties(qml/ShareSheet.qml PROPERTIES QT_RESOURCE_ALIAS ShareSheet.qml)
set_source_files_properties(qml/DirectSendView.qml PROPERTIES QT_RESOURCE_ALIAS DirectSendView.qml)
set_source_files_properties(qml/ActionBusyIndicator.qml PROPERTIES QT_RESOURCE_ALIAS ActionBusyIndicator.qml QT_QML_INTERNAL_TYPE TRUE)
set_source_files_properties(qml/ActionOperationLabel.qml PROPERTIES QT_RESOURCE_ALIAS ActionOperationLabel.qml QT_QML_INTERNAL_TYPE TRUE)
share_module(Share org.mauikit.share
    SOURCES share.h share.cpp linuxproviders_p.h linuxproviders.cpp
    QML_FILES qml/ShareSheet.qml qml/DirectSendView.qml
              qml/ActionBusyIndicator.qml qml/ActionOperationLabel.qml)
target_include_directories(Share PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/MauiKitShare>")
target_link_libraries(Share PUBLIC Qt6::Qml PRIVATE MauiKit::ShareCore Qt6::Gui Qt6::Quick Qt6::QuickControls2)
install(FILES share.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/MauiKitShare)
include("${CMAKE_CURRENT_SOURCE_DIR}/../../translations/Translations.cmake" OPTIONAL)
