cmake_minimum_required(VERSION 3.18)

get_filename_component(FC_REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../.." ABSOLUTE)

if(TARGET third_party)
    set(SCREEN_THIRD_PARTY_TARGET third_party)
else()
    add_library(screen_third_party STATIC
        "${FC_REPO_ROOT}/third_party/monocypher/monocypher.c"
        "${FC_REPO_ROOT}/third_party/monocypher/monocypher-ed25519.c"
        "${FC_REPO_ROOT}/third_party/qrcodegen/qrcodegen.c"
    )
    target_include_directories(screen_third_party SYSTEM PUBLIC
        "${FC_REPO_ROOT}/third_party/monocypher"
        "${FC_REPO_ROOT}/third_party/qrcodegen"
    )
    set_target_properties(screen_third_party PROPERTIES
        C_STANDARD 11
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
        POSITION_INDEPENDENT_CODE ON
    )
    if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(screen_third_party PRIVATE -w)
        if(ANDROID)
            target_compile_options(screen_third_party PRIVATE -O3)
        endif()
    endif()
    set(SCREEN_THIRD_PARTY_TARGET screen_third_party)
endif()

add_library(screen_core STATIC
    "${CMAKE_CURRENT_SOURCE_DIR}/md_wire.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/md_crypto.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/md_pairing.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/md_fec.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/md_reliable.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/md_abr.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/md_transport.c"
)

target_include_directories(screen_core PUBLIC
    "${FC_REPO_ROOT}/include"
)

target_include_directories(screen_core PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
)

target_link_libraries(screen_core PRIVATE ${SCREEN_THIRD_PARTY_TARGET})

if(NOT ANDROID)
    find_package(Threads REQUIRED)
    target_link_libraries(screen_core PUBLIC Threads::Threads)
endif()

set_target_properties(screen_core PROPERTIES
    C_STANDARD 17
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
    POSITION_INDEPENDENT_CODE ON
)

if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(screen_core PRIVATE
        -std=c17
        -Wall
        -Wextra
        -Wpedantic
        -Wshadow
        -Wconversion
        -Werror
        -fstack-protector-strong
    )
    if(ANDROID)
        target_compile_options(screen_core PRIVATE -O3)
    endif()
    if(DEFINED SANITIZER_FLAGS AND SANITIZER_FLAGS)
        target_compile_options(screen_core PRIVATE ${SANITIZER_FLAGS})
        target_link_options(screen_core PUBLIC ${SANITIZER_FLAGS})
    endif()
endif()
