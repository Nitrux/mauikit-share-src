include(CMakeFindDependencyMacro)
find_dependency(Qt6 COMPONENTS Core Qml)
include("${CMAKE_CURRENT_LIST_DIR}/MauiKitShareTargets.cmake")
