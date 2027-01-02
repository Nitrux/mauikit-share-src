set(localsend_sources
    "${CMAKE_CURRENT_SOURCE_DIR}/identity.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/localsend.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/localsend_p.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/request.cpp")
target_sources(Share PRIVATE ${localsend_sources})
target_compile_definitions(Share PRIVATE MAUIKIT_LOCALSEND)
target_link_libraries(Share PRIVATE OpenSSL::Crypto)
install(FILES "${PROJECT_SOURCE_DIR}/firewalld/mauikit-localsend.xml" DESTINATION "${firewalld_dir}")

if(BUILD_TESTING)
    find_package(Qt6 REQUIRED COMPONENTS Test)
    add_executable(localsendtest "${PROJECT_SOURCE_DIR}/tests/localsendtest.cpp" ${localsend_sources})
    target_compile_features(localsendtest PRIVATE cxx_std_20)
    target_compile_definitions(localsendtest PRIVATE LOCALSEND_TEST)
    target_include_directories(localsendtest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(localsendtest PRIVATE Qt6::Network Qt6::Test OpenSSL::Crypto)
    add_test(NAME localsend COMMAND localsendtest)
endif()
