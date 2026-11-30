# Xbox Input → XInput Compatibility Layer

add_library(xbox_input STATIC
    xinput_device.c
    keyboard.c          # the key table and the one key map (every host)
)

target_include_directories(xbox_input PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

# The mapping rules (bindings, remapping, deadzones), also buildable alone;
# keyboard.c resolves its key map through them.
add_subdirectory(mapping)
target_link_libraries(xbox_input PUBLIC xbox_input_map)

if(WIN32)
    # Mouse+keyboard pad (RECOMP_MKB) reads Win32 raw input.
    target_sources(xbox_input PRIVATE mkb_input.c)
    # mingw-w64's libxinput.a imports XINPUT1_3.dll, the DirectX June 2010
    # redistributable: stock Windows 10/11 lacks it and the exe dies with
    # 0xC0000135 before main. Proton ships it, so only native Windows shows
    # this. XINPUT1_4.dll is part of Windows since 8. The Windows SDK's
    # xinput.lib already imports 1_4 and the SDK has no xinput1_4.lib, so
    # MSVC keeps the plain name. tests/input_xinput_imports checks the result.
    target_link_libraries(xbox_input PUBLIC platform
        $<IF:$<BOOL:${MINGW}>,xinput1_4,xinput>)
else()
    # keyboard_sdl.c turns SDL2 window events into key-table updates, and its
    # only caller is fb_present_sdl.c, so a client that owns its own window
    # (which feeds the key table through xbox_InputKeySet) does not need it.
    #
    # With RECOMP_NO_SDL2 the gamepad backend moves too: xinput_sdl3.c provides
    # the same xbox_Input* contract on SDL3's SDL_Gamepad API. That is the last
    # SDL2 consumer in the runtime, so setting the switch takes SDL2 out of the
    # link completely -- which matters because two SDLs in one process is not a
    # supported state but a coin toss over which one every caller gets.
    if(RECOMP_NO_SDL2)
        find_package(SDL3 CONFIG QUIET)
        if(NOT SDL3_FOUND AND NOT TARGET SDL3::SDL3)
            find_path(SDL3_INCLUDE_DIR SDL3/SDL.h)
            find_library(SDL3_LIBRARY NAMES SDL3 libSDL3)
            if(SDL3_INCLUDE_DIR AND SDL3_LIBRARY)
                set(SDL3_FOUND TRUE)
            endif()
        endif()
        target_sources(xbox_input PRIVATE xinput_sdl3.c)
        target_compile_definitions(xbox_input PRIVATE RECOMP_INPUT_SDL3)
        if(TARGET SDL3::SDL3)
            target_link_libraries(xbox_input PUBLIC platform SDL3::SDL3)
        elseif(SDL3_FOUND)
            target_link_libraries(xbox_input PUBLIC platform ${SDL3_LIBRARY})
            target_include_directories(xbox_input PRIVATE ${SDL3_INCLUDE_DIR})
        else()
            message(FATAL_ERROR "RECOMP_NO_SDL2 needs SDL3 for the gamepad backend")
        endif()
    else()
        find_package(SDL2 REQUIRED)
        # The SDL window's key and focus events into that table.
        target_sources(xbox_input PRIVATE keyboard_sdl.c)
        target_link_libraries(xbox_input PUBLIC platform SDL2::SDL2)
    endif()
endif()

if(MSVC)
    target_compile_options(xbox_input PRIVATE /W4 /O2)
else()
    target_compile_options(xbox_input PRIVATE -Wall -Wextra -O2)
endif()
