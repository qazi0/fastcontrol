# Unified Sanitizer, Leak, Concurrency, And Dormancy Test Targets
# Included optionally from top-level CMakeLists.txt via:
#   include(tests/SanitizerTests.cmake OPTIONAL)

set(_FC_TEST_LIBS relay_lib)

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_unified_leaks.c")
    add_executable(test_unified_leaks tests/test_unified_leaks.c)
    target_include_directories(test_unified_leaks PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/screen/core")
    target_compile_options(test_unified_leaks PRIVATE ${STRICT_WARNINGS} ${SANITIZER_FLAGS})
    target_link_libraries(test_unified_leaks PRIVATE ${_FC_TEST_LIBS})
    if(SANITIZER_FLAGS)
        target_link_options(test_unified_leaks PRIVATE ${SANITIZER_FLAGS})
    endif()
    add_test(NAME test_unified_leaks COMMAND test_unified_leaks)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_unified_concurrency.c")
    add_executable(test_unified_concurrency tests/test_unified_concurrency.c)
    target_compile_options(test_unified_concurrency PRIVATE ${STRICT_WARNINGS} ${SANITIZER_FLAGS})
    target_link_libraries(test_unified_concurrency PRIVATE ${_FC_TEST_LIBS})
    if(SANITIZER_FLAGS)
        target_link_options(test_unified_concurrency PRIVATE ${SANITIZER_FLAGS})
    endif()
    add_test(NAME test_unified_concurrency COMMAND test_unified_concurrency)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_dormancy_and_grok.c")
    add_executable(test_dormancy_and_grok tests/test_dormancy_and_grok.c)
    target_compile_options(test_dormancy_and_grok PRIVATE ${STRICT_WARNINGS} ${SANITIZER_FLAGS})
    target_compile_definitions(test_dormancy_and_grok PRIVATE
        FASTCONTROL_BIN_PATH="$<TARGET_FILE:fastcontrol>"
    )
    target_link_libraries(test_dormancy_and_grok PRIVATE ${_FC_TEST_LIBS})
    if(SANITIZER_FLAGS)
        target_link_options(test_dormancy_and_grok PRIVATE ${SANITIZER_FLAGS})
    endif()
    add_test(NAME test_dormancy_and_grok COMMAND test_dormancy_and_grok)
endif()

if(APPLE AND (NOT DEFINED ENABLE_SCREEN_HOST OR ENABLE_SCREEN_HOST))
    get_property(_FC_ENABLED_LANGS GLOBAL PROPERTY ENABLED_LANGUAGES)
    if("OBJCXX" IN_LIST _FC_ENABLED_LANGS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_screen_macos_leaks.mm")
        add_executable(test_screen_macos_leaks tests/test_screen_macos_leaks.mm)
        target_include_directories(test_screen_macos_leaks PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/screen/macos")
        set_target_properties(test_screen_macos_leaks PROPERTIES
            CXX_STANDARD 17
            CXX_STANDARD_REQUIRED ON
            CXX_EXTENSIONS OFF
        )
        target_compile_options(test_screen_macos_leaks PRIVATE
            -Wall
            -Wextra
            -Wshadow
            -Werror
            -fobjc-arc
            -fstack-protector-strong
            ${SANITIZER_FLAGS}
        )
        target_link_libraries(test_screen_macos_leaks PRIVATE
            ${_FC_TEST_LIBS}
            "-framework Foundation"
            "-framework CoreFoundation"
            "-framework CoreGraphics"
            "-framework CoreMedia"
            "-framework CoreVideo"
            "-framework VideoToolbox"
        )
        if(SANITIZER_FLAGS)
            target_link_options(test_screen_macos_leaks PRIVATE ${SANITIZER_FLAGS})
        endif()
        add_test(NAME test_screen_macos_leaks COMMAND test_screen_macos_leaks)
    endif()
endif()
