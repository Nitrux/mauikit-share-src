# Embed the compiled catalogs only in the library that owns the UI.
qt6_add_resources(share_translation_resources
    "${CMAKE_CURRENT_LIST_DIR}/tolktolk_8938e62ed3154597.qrc")
target_sources(Share PRIVATE ${share_translation_resources}
    "${CMAKE_CURRENT_LIST_DIR}/translator.cpp")
