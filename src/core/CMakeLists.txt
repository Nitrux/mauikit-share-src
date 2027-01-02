if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(identity_sources deviceidentity.h deviceidentity.cpp
        nearbydiscovery.h nearbydiscovery.cpp nearbypresence_p.h)
    install(FILES deviceidentity.h nearbydiscovery.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/MauiKitShare)
endif()

share_module(ShareCore org.mauikit.share.direct
    SOURCES ${identity_sources} qml/directsessions.cpp qml/directsessions.h
            lan/invitation.cpp lan/invitation_p.h lan/portmapping.cpp lan/portmapping_p.h
            lan/igd.cpp lan/igd_p.h
            lan/beacon.cpp lan/beacon.h lan/lansession.cpp lan/lansession.h
            transport/tcptransport.cpp transport/tcptransport.h
            transport/udp.cpp transport/udp_p.h
            session/transferstatemachine.cpp session/transferstatemachine.h
            transport/transport.cpp transport/transport.h
            crypto/session.cpp crypto/session.h protocol/protocol.cpp protocol/protocol.h)
target_include_directories(ShareCore PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/qml" PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/MauiKitShare>")
target_link_libraries(ShareCore PUBLIC Qt6::Core PRIVATE Qt6::Network Qt6::Qml PkgConfig::Sodium)
install(FILES crypto/session.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/MauiKitShare/crypto)
install(FILES protocol/protocol.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/MauiKitShare/protocol)
install(FILES transport/transport.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/MauiKitShare/transport)
install(FILES session/transferstatemachine.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/MauiKitShare/session)
install(FILES lan/beacon.h lan/lansession.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/MauiKitShare/lan)
