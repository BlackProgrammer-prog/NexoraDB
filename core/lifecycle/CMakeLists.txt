find_package(CURL REQUIRED)
add_library(nexora_lifecycle STATIC
    version/Version.cpp release_registry/Manifest.cpp release_registry/Providers.cpp
    compatibility/Compatibility.cpp downloader/Http.cpp persistence/Persistence.cpp
    coordinator/Controller.cpp platform/Process.cpp inventory/Installation.cpp migration/Migration.cpp)
target_include_directories(nexora_lifecycle PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(nexora_lifecycle PUBLIC nlohmann_json::nlohmann_json
    unofficial-sodium::sodium Threads::Threads PRIVATE CURL::libcurl)
target_compile_definitions(nexora_lifecycle PUBLIC NEXORA_LIFECYCLE_VERSION="${PROJECT_VERSION}")
