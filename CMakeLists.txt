cmake_minimum_required(VERSION 3.20)
project(audio_router CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_executable(audio_router src/main.cpp)
target_include_directories(audio_router PRIVATE include src)

if (WIN32)
    target_sources(audio_router PRIVATE
        src/windows/wasapi_capture.cpp
        src/windows/wasapi_render.cpp
        src/windows/win_router.cpp
    )
    target_link_libraries(audio_router PRIVATE ole32 avrt)
    # Unicode WinAPI entry points, matching the wide-string device APIs used above.
    target_compile_definitions(audio_router PRIVATE UNICODE _UNICODE)

elseif (APPLE)
    enable_language(OBJCXX)
    set_source_files_properties(
        src/macos/coreaudio_tap.mm
        src/macos/coreaudio_render.cpp
        src/macos/mac_router.mm
        PROPERTIES LANGUAGE OBJCXX
    )
    target_sources(audio_router PRIVATE
        src/macos/coreaudio_tap.mm
        src/macos/coreaudio_render.cpp
        src/macos/mac_router.mm
    )

    find_library(CORE_AUDIO_LIB CoreAudio REQUIRED)
    find_library(AUDIO_TOOLBOX_LIB AudioToolbox REQUIRED)
    find_library(AUDIO_UNIT_LIB AudioUnit REQUIRED)
    find_library(CORE_FOUNDATION_LIB CoreFoundation REQUIRED)
    target_link_libraries(audio_router PRIVATE
        ${CORE_AUDIO_LIB} ${AUDIO_TOOLBOX_LIB} ${AUDIO_UNIT_LIB} ${CORE_FOUNDATION_LIB}
    )

    # Core Audio Process Taps require macOS 14.4+ (Sonoma).
    set(CMAKE_OSX_DEPLOYMENT_TARGET "14.4" CACHE STRING "Minimum macOS version" FORCE)

    # System audio capture requires the app to be code-signed with an
    # entitlement covering audio-capture permission (TCC), and typically
    # a hardened-runtime signed bundle rather than a bare CLI binary for
    # the permission prompt to attribute correctly. See README.md.
    set_target_properties(audio_router PROPERTIES
        MACOSX_BUNDLE FALSE
    )

else()
    message(WARNING
        "audio-router only implements capture/render backends for Windows "
        "(WASAPI) and macOS (Core Audio). This target will build but "
        "print an error at runtime on other platforms.")
endif()
