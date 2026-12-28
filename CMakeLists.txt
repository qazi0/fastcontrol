cmake_minimum_required(VERSION 3.20)
project(fastcontrol VERSION 1.0.0 LANGUAGES C)

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(ENABLE_ASAN "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(ENABLE_TSAN "Enable ThreadSanitizer" OFF)
option(STATIC_OPENSSL "Link OpenSSL statically for portable release binaries" OFF)
option(ENABLE_SCREEN_HOST "Enable native ScreenCaptureKit/VideoToolbox screen streaming host" ${APPLE})

if(ENABLE_ASAN AND ENABLE_TSAN)
    message(FATAL_ERROR "ENABLE_ASAN and ENABLE_TSAN cannot both be ON")
endif()

if(APPLE AND ENABLE_SCREEN_HOST)
    enable_language(OBJCXX)
    set(CMAKE_CXX_STANDARD 17)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    set(CMAKE_CXX_EXTENSIONS OFF)
endif()

if(APPLE AND EXISTS "/opt/homebrew/opt/openssl@3")
    list(PREPEND CMAKE_PREFIX_PATH "/opt/homebrew/opt/openssl@3")
    set(OPENSSL_ROOT_DIR "/opt/homebrew/opt/openssl@3")
endif()

if(STATIC_OPENSSL)
    set(OPENSSL_USE_STATIC_LIBS TRUE)
endif()

find_package(OpenSSL 3 REQUIRED)
find_package(ZLIB REQUIRED)
find_package(Threads REQUIRED)
find_package(Python3 REQUIRED COMPONENTS Interpreter)

set(STRICT_WARNINGS -Wall -Wextra -Wpedantic -Wshadow -Werror -fstack-protector-strong)
if(CMAKE_C_COMPILER_ID STREQUAL "GNU")
    list(APPEND STRICT_WARNINGS -Wno-format-truncation)
endif()
set(SANITIZER_FLAGS "")
if(ENABLE_ASAN)
    set(SANITIZER_FLAGS -fsanitize=address,undefined -fno-omit-frame-pointer)
elseif(ENABLE_TSAN)
    set(SANITIZER_FLAGS -fsanitize=thread -fno-omit-frame-pointer)
endif()

# Single vendored third-party library (yyjson + single qrcodegen + monocypher).
add_library(third_party STATIC
    third_party/yyjson.c
    third_party/qrcodegen/qrcodegen.c
    third_party/monocypher/monocypher.c
    third_party/monocypher/monocypher-ed25519.c
)
target_include_directories(third_party SYSTEM PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/qrcodegen"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/monocypher"
)
target_compile_options(third_party PRIVATE -w ${SANITIZER_FLAGS})
if(SANITIZER_FLAGS)
    target_link_options(third_party PUBLIC ${SANITIZER_FLAGS})
endif()

# Shared C17 screen transport/crypto/FEC/wire core (also linked by Android JNI).
add_subdirectory(src/screen/core)
if(SANITIZER_FLAGS)
    target_compile_options(screen_core PRIVATE ${SANITIZER_FLAGS})
    target_link_options(screen_core PUBLIC ${SANITIZER_FLAGS})
endif()

# Embed static web/ assets into build/webfs_data.c at build time.
file(GLOB_RECURSE WEB_ASSETS CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/web/*"
)
set(WEBFS_DATA_C "${CMAKE_BINARY_DIR}/webfs_data.c")
add_custom_command(
    OUTPUT "${WEBFS_DATA_C}"
    COMMAND Python3::Interpreter
        "${CMAKE_CURRENT_SOURCE_DIR}/scripts/embed_web.py"
        "${CMAKE_CURRENT_SOURCE_DIR}/web"
        "${WEBFS_DATA_C}"
    DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/scripts/embed_web.py"
        ${WEB_ASSETS}
    COMMENT "Embedding web/ assets into webfs_data.c"
    VERBATIM
)

# Core static library linked by fastcontrol and all test targets.
set(RELAY_LIB_SOURCES
    src/util.c
    src/hub.c
    src/net.c
    src/tls.c
    src/http.c
    src/ws.c
    src/pairing.c
    src/files.c
    src/speech.c
    src/control_panel.c
    src/ipc.c
    src/immer.c
    src/rollout.c
    src/codex_appserver.c
    src/codex.c
    src/claude_transcript.c
    src/claude_registry.c
    src/claude.c
    src/usage.c
    src/antigravity_rpc.c
    src/antigravity.c
    src/grok.c
    "${WEBFS_DATA_C}"
)

if(NOT (APPLE AND ENABLE_SCREEN_HOST))
    list(APPEND RELAY_LIB_SOURCES src/screen/fc_screen_stub.c)
endif()

add_library(relay_lib STATIC ${RELAY_LIB_SOURCES})
target_include_directories(relay_lib PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)
target_include_directories(relay_lib PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
if(APPLE)
    target_compile_definitions(relay_lib PUBLIC _DARWIN_C_SOURCE)
else()
    target_compile_definitions(relay_lib PUBLIC _GNU_SOURCE _POSIX_C_SOURCE=200809L _DEFAULT_SOURCE)
endif()
target_compile_options(relay_lib PRIVATE ${STRICT_WARNINGS} ${SANITIZER_FLAGS})
target_link_libraries(relay_lib PUBLIC
    third_party
    screen_core
    OpenSSL::SSL
    OpenSSL::Crypto
    ZLIB::ZLIB
    sqlite3
    Threads::Threads
)
if(APPLE)
    target_link_libraries(relay_lib PUBLIC
        "-framework CoreFoundation"
        "-framework SystemConfiguration"
    )
else()
    target_link_libraries(relay_lib PUBLIC m)
endif()
if(SANITIZER_FLAGS)
    target_link_options(relay_lib PUBLIC ${SANITIZER_FLAGS})
endif()

if(APPLE AND ENABLE_SCREEN_HOST)
    add_library(screen_macos STATIC
        src/screen/macos/md_host.c
        src/screen/macos/md_capture.mm
        src/screen/macos/md_encoder.mm
        src/screen/macos/md_decoder_verify.mm
        src/screen/macos/md_input_macos.mm
        src/screen/macos/md_windows_macos.mm
        src/screen/macos/md_keychain.mm
        src/screen/macos/md_menubar.mm
    )
    target_include_directories(screen_macos PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
    )
    target_include_directories(screen_macos PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/screen/macos"
    )
    target_compile_definitions(screen_macos PUBLIC _DARWIN_C_SOURCE)
    target_compile_options(screen_macos PRIVATE
        -Wall
        -Wextra
        -Wshadow
        -Werror
        -fstack-protector-strong
        $<$<COMPILE_LANGUAGE:C>:-Wpedantic>
        $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>
        ${SANITIZER_FLAGS}
    )
    target_link_libraries(screen_macos PUBLIC
        third_party
        screen_core
        "-framework AppKit"
        "-framework ApplicationServices"
        "-framework Carbon"
        "-framework CoreFoundation"
        "-framework CoreGraphics"
        "-framework CoreImage"
        "-framework CoreMedia"
        "-framework CoreVideo"
        "-framework Foundation"
        "-framework IOKit"
        "-framework LocalAuthentication"
        "-framework ScreenCaptureKit"
        "-framework Security"
        "-framework VideoToolbox"
    )
    if(SANITIZER_FLAGS)
        target_link_options(screen_macos PUBLIC ${SANITIZER_FLAGS})
    endif()
    target_link_libraries(relay_lib PUBLIC screen_macos)
endif()

add_executable(fastcontrol src/main.c)
target_compile_options(fastcontrol PRIVATE ${STRICT_WARNINGS} ${SANITIZER_FLAGS})
target_link_libraries(fastcontrol PRIVATE relay_lib)
if(SANITIZER_FLAGS)
    target_link_options(fastcontrol PRIVATE ${SANITIZER_FLAGS})
endif()

if(APPLE)
    find_program(SWIFTC_BIN swiftc)
    if(SWIFTC_BIN AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/speech/parakeet_ane.swift")
        add_custom_command(
            OUTPUT "${CMAKE_BINARY_DIR}/parakeet-ane"
            COMMAND "${SWIFTC_BIN}" -O "${CMAKE_CURRENT_SOURCE_DIR}/src/speech/parakeet_ane.swift" -o "${CMAKE_BINARY_DIR}/parakeet-ane"
            DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/speech/parakeet_ane.swift"
            COMMENT "Compiling native Apple Neural Engine Parakeet runner"
            VERBATIM
        )
        add_custom_target(parakeet_ane DEPENDS "${CMAKE_BINARY_DIR}/parakeet-ane")
    endif()
endif()

enable_testing()
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_core.c")
    add_executable(test_core tests/test_core.c)
    target_compile_options(test_core PRIVATE ${STRICT_WARNINGS} ${SANITIZER_FLAGS})
    target_link_libraries(test_core PRIVATE relay_lib)
    if(SANITIZER_FLAGS)
        target_link_options(test_core PRIVATE ${SANITIZER_FLAGS})
    endif()
    add_test(NAME test_core COMMAND test_core)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_session_sync.c")
    add_executable(test_session_sync tests/test_session_sync.c)
    target_compile_options(test_session_sync PRIVATE ${STRICT_WARNINGS} ${SANITIZER_FLAGS})
    target_link_libraries(test_session_sync PRIVATE relay_lib)
    if(SANITIZER_FLAGS)
        target_link_options(test_session_sync PRIVATE ${SANITIZER_FLAGS})
    endif()
    add_test(NAME test_session_sync COMMAND test_session_sync)
endif()

include(tests/SanitizerTests.cmake OPTIONAL)
