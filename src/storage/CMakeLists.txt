share_module(ShareStorage org.mauikit.share.storage
    SOURCES syncsession.h syncsession.cpp storagesession.h storagesession.cpp filesystem_p.h filesystem.cpp)
target_include_directories(ShareStorage PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/MauiKitShare/storage>")
target_link_libraries(ShareStorage PUBLIC ShareCore Qt6::Qml PRIVATE Qt6::Network PkgConfig::Sodium)
install(FILES syncsession.h storagesession.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/MauiKitShare/storage)
