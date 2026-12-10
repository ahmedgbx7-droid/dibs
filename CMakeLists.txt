cmake_minimum_required(VERSION 3.14)
project(dibs LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# cpp-httplib is bundled in third_party/ so the build never downloads anything.
option(DIBS_USE_SYSTEM_HTTPLIB "Use the system copy of cpp-httplib instead of the bundled one" OFF)

find_package(Threads REQUIRED)
find_package(nlohmann_json REQUIRED)

add_executable(dibs src/main.cpp)
target_link_libraries(dibs PRIVATE Threads::Threads nlohmann_json::nlohmann_json)

if(DIBS_USE_SYSTEM_HTTPLIB)
    find_path(HTTPLIB_INCLUDE_DIR httplib.h REQUIRED)
else()
    set(HTTPLIB_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/httplib")
endif()
target_include_directories(dibs SYSTEM PRIVATE "${HTTPLIB_INCLUDE_DIR}")

# Optional features of cpp-httplib: HTTPS (fetch_url), gzip and brotli.
find_package(OpenSSL QUIET)
if(OpenSSL_FOUND)
    target_compile_definitions(dibs PRIVATE CPPHTTPLIB_OPENSSL_SUPPORT)
    target_link_libraries(dibs PRIVATE OpenSSL::SSL OpenSSL::Crypto)
else()
    message(WARNING "OpenSSL not found: fetch_url will not support https")
endif()

find_package(ZLIB QUIET)
if(ZLIB_FOUND)
    target_compile_definitions(dibs PRIVATE CPPHTTPLIB_ZLIB_SUPPORT)
    target_link_libraries(dibs PRIVATE ZLIB::ZLIB)
endif()

find_path(BROTLI_INCLUDE_DIR brotli/decode.h)
find_library(BROTLI_COMMON_LIB brotlicommon)
find_library(BROTLI_ENC_LIB brotlienc)
find_library(BROTLI_DEC_LIB brotlidec)
if(BROTLI_INCLUDE_DIR AND BROTLI_COMMON_LIB AND BROTLI_ENC_LIB AND BROTLI_DEC_LIB)
    target_compile_definitions(dibs PRIVATE CPPHTTPLIB_BROTLI_SUPPORT)
    target_include_directories(dibs SYSTEM PRIVATE "${BROTLI_INCLUDE_DIR}")
    target_link_libraries(dibs PRIVATE ${BROTLI_ENC_LIB} ${BROTLI_DEC_LIB} ${BROTLI_COMMON_LIB})
endif()

install(TARGETS dibs RUNTIME DESTINATION bin)
install(DIRECTORY extensions/ DESTINATION share/dibs/extensions
        FILES_MATCHING PATTERN "*.cpp")
