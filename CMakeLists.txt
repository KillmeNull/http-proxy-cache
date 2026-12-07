cmake_minimum_required(VERSION 3.15)
project(HttpProxy LANGUAGES CXX)

add_executable(http_proxy
    src/main.cpp
    src/config.cpp
    src/admin_console.cpp
    src/proxy_server.cpp
    src/client_session.cpp
    src/http_parser.cpp
    src/http_upstream.cpp
    src/cache.cpp
    src/logger.cpp
    src/url_filter.cpp
)

target_include_directories(http_proxy PRIVATE include)
target_compile_definitions(http_proxy PRIVATE NOMINMAX)
target_link_libraries(http_proxy PRIVATE ws2_32)

set_target_properties(http_proxy PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
    RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_CURRENT_BINARY_DIR}"
)

add_custom_target(demo
    COMMAND python.exe -B "${CMAKE_CURRENT_SOURCE_DIR}/scripts/run_demo.py"
            "$<TARGET_FILE:http_proxy>" --new-console
    COMMENT "Opening the HTTP proxy demo"
    VERBATIM
)
add_dependencies(demo http_proxy)
