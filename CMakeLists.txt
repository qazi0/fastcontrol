cmake_minimum_required(VERSION 3.20)
cmake_policy(SET CMP0091 NEW)
if(WIN32)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>" CACHE STRING "MSVC runtime library")
endif()

project(fastcontrol VERSION 0.8.4 LANGUAGES C)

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
set(_FC_DEFAULT_SCREEN_HOST OFF)
if(APPLE OR WIN32 OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(_FC_DEFAULT_SCREEN_HOST ON)
endif()
option(ENABLE_SCREEN_HOST "Enable native screen streaming host" ${_FC_DEFAULT_SCREEN_HOST})

if(ENABLE_ASAN AND ENABLE_TSAN)
    message(FATAL_ERROR "ENABLE_ASAN and ENABLE_TSAN cannot both be ON")
endif()

if(APPLE AND ENABLE_SCREEN_HOST)
    enable_language(OBJCXX)
    set(CMAKE_CXX_STANDARD 17)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    set(CMAKE_CXX_EXTENSIONS OFF)
elseif(WIN32 AND ENABLE_SCREEN_HOST)
    enable_language(CXX)
    set(CMAKE_CXX_STANDARD 17)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    set(CMAKE_CXX_EXTENSIONS OFF)
endif()

if(WIN32)
    set(FC_WIN_DEPS_DIR "C:/fc-deps" CACHE PATH "Windows static /MT dependencies directory (openssl, zlib, sqlite3)")

    if(EXISTS "${FC_WIN_DEPS_DIR}/openssl/lib/libssl.lib" AND EXISTS "${FC_WIN_DEPS_DIR}/openssl/lib/libcrypto.lib")
        add_library(OpenSSL::Crypto STATIC IMPORTED)
        set_target_properties(OpenSSL::Crypto PROPERTIES
            IMPORTED_LOCATION "${FC_WIN_DEPS_DIR}/openssl/lib/libcrypto.lib"
            INTERFACE_INCLUDE_DIRECTORIES "${FC_WIN_DEPS_DIR}/openssl/include"
            INTERFACE_LINK_LIBRARIES "ws2_32;crypt32;advapi32;user32;bcrypt"
        )
        add_library(OpenSSL::SSL STATIC IMPORTED)
        set_target_properties(OpenSSL::SSL PROPERTIES
            IMPORTED_LOCATION "${FC_WIN_DEPS_DIR}/openssl/lib/libssl.lib"
            INTERFACE_INCLUDE_DIRECTORIES "${FC_WIN_DEPS_DIR}/openssl/include"
            INTERFACE_LINK_LIBRARIES OpenSSL::Crypto
        )
    else()
        set(OPENSSL_USE_STATIC_LIBS TRUE)
        list(PREPEND CMAKE_PREFIX_PATH "${FC_WIN_DEPS_DIR}/openssl")
        find_package(OpenSSL 3 REQUIRED)
    endif()

    if(EXISTS "${FC_WIN_DEPS_DIR}/zlib/lib/zlibstatic.lib")
        add_library(ZLIB::ZLIB STATIC IMPORTED)
        set_target_properties(ZLIB::ZLIB PROPERTIES
            IMPORTED_LOCATION "${FC_WIN_DEPS_DIR}/zlib/lib/zlibstatic.lib"
            INTERFACE_INCLUDE_DIRECTORIES "${FC_WIN_DEPS_DIR}/zlib/include"
        )
    else()
        list(PREPEND CMAKE_PREFIX_PATH "${FC_WIN_DEPS_DIR}/zlib")
        find_package(ZLIB REQUIRED)
    endif()

    if(EXISTS "${FC_WIN_DEPS_DIR}/sqlite3/lib/sqlite3.lib")
        add_library(fc_sqlite3 STATIC IMPORTED)
        set_target_properties(fc_sqlite3 PROPERTIES
            IMPORTED_LOCATION "${FC_WIN_DEPS_DIR}/sqlite3/lib/sqlite3.lib"
            INTERFACE_INCLUDE_DIRECTORIES "${FC_WIN_DEPS_DIR}/sqlite3/include;${FC_WIN_DEPS_DIR}/sqlite3"
        )
        set(FC_SQLITE3_TARGET fc_sqlite3)
    elseif(EXISTS "${FC_WIN_DEPS_DIR}/sqlite3/sqlite3.c")
        add_library(fc_sqlite3 STATIC "${FC_WIN_DEPS_DIR}/sqlite3/sqlite3.c")
        target_include_directories(fc_sqlite3 SYSTEM PUBLIC
            "${FC_WIN_DEPS_DIR}/sqlite3"
            "${FC_WIN_DEPS_DIR}/sqlite3/include"
        )
        target_compile_definitions(fc_sqlite3 PRIVATE SQLITE_THREADSAFE=1 SQLITE_ENABLE_FTS5)
        target_compile_options(fc_sqlite3 PRIVATE /w)
        set(FC_SQLITE3_TARGET fc_sqlite3)
    else()
        set(FC_SQLITE3_TARGET sqlite3)
    endif()
else()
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
    set(FC_SQLITE3_TARGET sqlite3)
endif()

# The Linux screen host is built only where its development packages are installed, so relay-only
# machines need nothing new.
set(FC_LINUX_SCREEN_HOST OFF)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND ENABLE_SCREEN_HOST)
    set(_FC_LINUX_SCREEN_MODULES libpipewire-0.3 libva libva-drm libdrm dbus-1)
    set(_FC_LINUX_SCREEN_MISSING ${_FC_LINUX_SCREEN_MODULES})
    find_package(PkgConfig QUIET)
    if(PKG_CONFIG_FOUND)
        set(_FC_LINUX_SCREEN_MISSING "")
        foreach(_module IN LISTS _FC_LINUX_SCREEN_MODULES)
            pkg_check_modules(FC_${_module} QUIET IMPORTED_TARGET ${_module})
            if(NOT FC_${_module}_FOUND)
                list(APPEND _FC_LINUX_SCREEN_MISSING ${_module})
            endif()
        endforeach()
    endif()
    if(_FC_LINUX_SCREEN_MISSING)
        string(REPLACE ";" ", " _FC_LINUX_SCREEN_MISSING "${_FC_LINUX_SCREEN_MISSING}")
        message(STATUS "FastControl screen host: OFF, not found with pkg-config: ${_FC_LINUX_SCREEN_MISSING} (see docs/LINUX.md)")
    else()
        set(FC_LINUX_SCREEN_HOST ON)
        message(STATUS "FastControl screen host: PipeWire and VAAPI")
    endif()
endif()

set(FC_SCREEN_HOST OFF)
if(FC_LINUX_SCREEN_HOST OR ((APPLE OR WIN32) AND ENABLE_SCREEN_HOST))
    set(FC_SCREEN_HOST ON)
endif()

find_package(Python3 REQUIRED COMPONENTS Interpreter)

if(WIN32)
    set(FC_WIN32_COMPAT_H "${CMAKE_CURRENT_SOURCE_DIR}/include/fc_win32_compat.h")
    if(CMAKE_C_COMPILER_ID MATCHES "Clang" AND MSVC)
        set(STRICT_WARNINGS
            /GS
            /clang:-Wall
            /clang:-Wextra
            /clang:-Wshadow
            /clang:-Werror
            $<$<CONFIG:Release>:/clang:-O3>
        )
        set(STRICT_CXX_WARNINGS
            /GS
            /clang:-Wall
            /clang:-Wextra
            /clang:-Wshadow
            /clang:-Werror
            $<$<CONFIG:Release>:/clang:-O3>
        )
    elseif(MSVC)
        set(STRICT_WARNINGS /W4 /WX /GS)
        set(STRICT_CXX_WARNINGS /W4 /WX /GS)
    else()
        set(STRICT_WARNINGS -Wall -Wextra -Wpedantic -Wshadow -Werror -fstack-protector-strong)
        set(STRICT_CXX_WARNINGS -Wall -Wextra -Wshadow -Werror -fstack-protector-strong)
    endif()
    set(FC_THIRD_PARTY_NOWARN /w)
else()
    set(STRICT_WARNINGS -Wall -Wextra -Wpedantic -Wshadow -Werror -fstack-protector-strong)
    if(CMAKE_C_COMPILER_ID STREQUAL "GNU")
        # GCC 15 reports a false -Wrestrict overlap between two fields of one snapshot slot in
        # src/gui/fc_gui_core.c when it inlines snprintf at -O3.
        list(APPEND STRICT_WARNINGS -Wno-format-truncation -Wno-restrict)
    endif()
    set(FC_THIRD_PARTY_NOWARN -w)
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
target_compile_options(third_party PRIVATE ${FC_THIRD_PARTY_NOWARN} ${SANITIZER_FLAGS})
if(WIN32 AND CMAKE_C_COMPILER_ID MATCHES "Clang" AND MSVC)
    target_compile_options(third_party PRIVATE $<$<CONFIG:Release>:/clang:-O3>)
endif()
if(SANITIZER_FLAGS)
    target_link_options(third_party PUBLIC ${SANITIZER_FLAGS})
endif()

if(WIN32)
    add_library(fc_win32_compat STATIC
        src/fc_win32_compat.c
    )
    target_include_directories(fc_win32_compat PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
    )
    target_compile_definitions(fc_win32_compat PRIVATE FC_WIN32_COMPAT_IMPL=1)
    target_compile_options(fc_win32_compat PRIVATE ${STRICT_WARNINGS})
    target_compile_options(fc_win32_compat INTERFACE
        $<$<COMPILE_LANGUAGE:C>:-FI${FC_WIN32_COMPAT_H}>
    )
    target_link_libraries(fc_win32_compat PUBLIC ws2_32 bcrypt advapi32 user32)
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
    src/gui/fc_gui_core.c
    src/gui/fc_gui_image.c
    src/gui/fc_gui_client.c
    src/gui/fc_gui_cli.c
    src/gui/fc_gui_mcp.c
    "${WEBFS_DATA_C}"
)

if(NOT FC_SCREEN_HOST)
    list(APPEND RELAY_LIB_SOURCES src/screen/fc_screen_stub.c)
endif()
if(FC_LINUX_SCREEN_HOST OR NOT FC_SCREEN_HOST)
    list(APPEND RELAY_LIB_SOURCES src/screen/fc_gui_stub.c)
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
elseif(WIN32)
    target_compile_definitions(relay_lib PUBLIC
        _CRT_SECURE_NO_WARNINGS
        WIN32_LEAN_AND_MEAN
        NOMINMAX
    )
else()
    target_compile_definitions(relay_lib PUBLIC _GNU_SOURCE _POSIX_C_SOURCE=200809L _DEFAULT_SOURCE)
endif()
if(FC_SCREEN_HOST)
    target_compile_definitions(relay_lib PUBLIC FC_ENABLE_SCREEN_HOST=1)
endif()
target_compile_options(relay_lib PRIVATE ${STRICT_WARNINGS} ${SANITIZER_FLAGS})
target_link_libraries(relay_lib PUBLIC
    third_party
    screen_core
    OpenSSL::SSL
    OpenSSL::Crypto
    ZLIB::ZLIB
    ${FC_SQLITE3_TARGET}
)
if(WIN32)
    target_link_libraries(relay_lib PUBLIC
        fc_win32_compat
        ws2_32
        iphlpapi
        crypt32
        advapi32
        user32
        bcrypt
        shell32
        shlwapi
    )
elseif(APPLE)
    target_link_libraries(relay_lib PUBLIC
        Threads::Threads
        "-framework CoreFoundation"
        "-framework SystemConfiguration"
    )
else()
    target_link_libraries(relay_lib PUBLIC
        Threads::Threads
        m
    )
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
        src/screen/macos/md_viewer_macos.mm
        src/screen/macos/md_mac_app.mm
        src/screen/macos/fc_gui_macos.mm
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
        OpenSSL::Crypto
        "-framework AVFoundation"
        "-framework AudioToolbox"
        "-framework AppKit"
        "-framework ApplicationServices"
        "-framework Carbon"
        "-framework CoreFoundation"
        "-framework CoreGraphics"
        "-framework CoreImage"
        "-framework CoreMedia"
        "-framework CoreVideo"
        "-framework Foundation"
        "-framework ImageIO"
        "-framework IOKit"
        "-framework LocalAuthentication"
        "-framework QuartzCore"
        "-framework ScreenCaptureKit"
        "-framework Security"
        "-framework UniformTypeIdentifiers"
        "-framework VideoToolbox"
        "-framework Vision"
        "-framework WebKit"
    )
    if(SANITIZER_FLAGS)
        target_link_options(screen_macos PUBLIC ${SANITIZER_FLAGS})
    endif()
    target_link_libraries(relay_lib PUBLIC screen_macos)
endif()

if(WIN32 AND ENABLE_SCREEN_HOST)
    add_library(screen_windows STATIC
        src/screen/windows/md_host_win.c
        src/screen/windows/md_capture_win.cpp
        src/screen/windows/md_encoder_win.cpp
        src/screen/windows/md_input_win.cpp
        src/screen/windows/md_viewer_win.cpp
        src/screen/windows/md_win_app.cpp
        src/screen/windows/fc_gui_win.cpp
    )
    target_include_directories(screen_windows PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
    )
    target_include_directories(screen_windows PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/screen/windows"
    )
    target_compile_definitions(screen_windows PUBLIC
        _CRT_SECURE_NO_WARNINGS
        WIN32_LEAN_AND_MEAN
        NOMINMAX
    )
    target_compile_options(screen_windows PRIVATE
        $<$<COMPILE_LANGUAGE:C>:${STRICT_WARNINGS}>
        $<$<COMPILE_LANGUAGE:CXX>:${STRICT_CXX_WARNINGS}>
    )
    target_link_libraries(screen_windows PUBLIC
        third_party
        screen_core
        fc_win32_compat
        OpenSSL::Crypto
        d3d11
        dxgi
        mfplat
        mfuuid
        mfreadwrite
        dwmapi
        user32
        gdi32
        ole32
        oleaut32
        windowscodecs
        avrt
        winmm
        winhttp
        bcrypt
        ws2_32
        iphlpapi
        crypt32
        advapi32
        shell32
        shlwapi
        uuid
        version
    )
    if(EXISTS "${FC_WIN_DEPS_DIR}/webview2/include/WebView2.h" AND
       EXISTS "${FC_WIN_DEPS_DIR}/webview2/lib/WebView2LoaderStatic.lib")
        target_compile_definitions(screen_windows PRIVATE FC_HAVE_WEBVIEW2=1)
        target_include_directories(screen_windows SYSTEM PRIVATE
            "${FC_WIN_DEPS_DIR}/webview2/include"
        )
        target_link_libraries(screen_windows PUBLIC
            "${FC_WIN_DEPS_DIR}/webview2/lib/WebView2LoaderStatic.lib"
        )
        message(STATUS "FastControl Windows GUI: static Edge WebView2 enabled (${FC_WIN_DEPS_DIR}/webview2)")
    else()
        message(STATUS "FastControl Windows GUI: WebView2LoaderStatic not found in ${FC_WIN_DEPS_DIR}/webview2 (building viewer without embedded WebView2)")
    endif()
    target_link_libraries(relay_lib PUBLIC screen_windows)
endif()

if(FC_LINUX_SCREEN_HOST)
    add_library(screen_linux STATIC
        src/screen/linux/md_host_linux.c
        src/screen/linux/md_capture_linux.c
        src/screen/linux/md_encoder_linux.c
        src/screen/linux/md_session_linux.c
        src/screen/linux/md_input_linux.c
    )
    target_include_directories(screen_linux PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
    )
    target_include_directories(screen_linux PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/screen/linux"
    )
    target_compile_definitions(screen_linux PUBLIC _GNU_SOURCE)
    target_compile_options(screen_linux PRIVATE ${STRICT_WARNINGS} ${SANITIZER_FLAGS})
    target_link_libraries(screen_linux PUBLIC
        third_party
        screen_core
        Threads::Threads
        PkgConfig::FC_libpipewire-0.3
        PkgConfig::FC_libva
        PkgConfig::FC_libva-drm
        PkgConfig::FC_libdrm
        PkgConfig::FC_dbus-1
    )
    # The host calls back into the hub, so the two libraries need each other.
    target_link_libraries(screen_linux PRIVATE relay_lib)
    if(SANITIZER_FLAGS)
        target_link_options(screen_linux PUBLIC ${SANITIZER_FLAGS})
    endif()
    target_link_libraries(relay_lib PUBLIC screen_linux)
endif()

set(FASTCONTROL_SOURCES src/main.c)
if(WIN32 AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/contrib/fastcontrol.rc")
    list(APPEND FASTCONTROL_SOURCES contrib/fastcontrol.rc)
endif()

add_executable(fastcontrol ${FASTCONTROL_SOURCES})
target_compile_options(fastcontrol PRIVATE
    $<$<COMPILE_LANGUAGE:C>:${STRICT_WARNINGS}>
    ${SANITIZER_FLAGS}
)
target_link_libraries(fastcontrol PRIVATE relay_lib)
if(WIN32 AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/contrib/fastcontrol.rc")
    # Disable MSVC auto-manifest generation since contrib/fastcontrol.rc embeds RT_MANIFEST.
    target_link_options(fastcontrol PRIVATE /MANIFEST:NO)
endif()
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

if(WIN32 AND ENABLE_SCREEN_HOST AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_screen_win.cpp")
    add_executable(test_screen_win tests/test_screen_win.cpp)
    target_include_directories(test_screen_win PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/screen/windows"
    )
    target_compile_options(test_screen_win PRIVATE ${STRICT_CXX_WARNINGS})
    target_link_libraries(test_screen_win PRIVATE relay_lib)
    add_test(NAME test_screen_win COMMAND test_screen_win)
endif()

if(WIN32 AND ENABLE_SCREEN_HOST AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_win_viewer.cpp")
    add_executable(test_win_viewer tests/test_win_viewer.cpp)
    target_include_directories(test_win_viewer PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/screen/windows"
    )
    target_compile_options(test_win_viewer PRIVATE ${STRICT_CXX_WARNINGS})
    target_link_libraries(test_win_viewer PRIVATE relay_lib)
    add_test(NAME test_win_viewer COMMAND test_win_viewer)
endif()

if(FC_LINUX_SCREEN_HOST AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_screen_linux.c")
    add_executable(test_screen_linux tests/test_screen_linux.c)
    target_include_directories(test_screen_linux PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/screen/linux")
    target_compile_options(test_screen_linux PRIVATE ${STRICT_WARNINGS} ${SANITIZER_FLAGS})
    target_link_libraries(test_screen_linux PRIVATE relay_lib)
    if(SANITIZER_FLAGS)
        target_link_options(test_screen_linux PRIVATE ${SANITIZER_FLAGS})
    endif()
    add_test(NAME test_screen_linux COMMAND test_screen_linux)
endif()

if(NOT WIN32)
    include(tests/SanitizerTests.cmake OPTIONAL)
endif()
