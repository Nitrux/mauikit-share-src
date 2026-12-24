share_module(ShareCore org.mauikit.share.direct
    SOURCES qml/directsessions.cpp qml/directsessions.h
            transport/online.cpp transport/online.h transport/relay.cpp transport/relay_p.h
            lan/beacon.cpp lan/beacon.h lan/lansession.cpp lan/lansession.h
            transport/tcptransport.cpp transport/tcptransport.h
            session/transferstatemachine.cpp session/transferstatemachine.h
            transport/transport.cpp transport/transport.h
            crypto/session.cpp crypto/session.h protocol/protocol.cpp protocol/protocol.h)
target_include_directories(ShareCore PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/qml" PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/MauiKitShare>")
target_link_libraries(ShareCore PUBLIC Qt6::Core PRIVATE Qt6::Network Qt6::Qml Qt6::WebSockets PkgConfig::Sodium)
install(FILES crypto/session.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/MauiKitShare/crypto)
install(FILES protocol/protocol.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/MauiKitShare/protocol)
install(FILES transport/transport.h transport/online.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/MauiKitShare/transport)
install(FILES session/transferstatemachine.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/MauiKitShare/session)
install(FILES lan/beacon.h lan/lansession.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/MauiKitShare/lan)
