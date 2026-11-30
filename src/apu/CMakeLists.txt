# MCPX APU Emulation Library
# Extracted from xemu (https://github.com/xemu-project/xemu)
#
# Voice Processor (VP): ADPCM/PCM decode, sample mixing, envelopes, filters
# Global Processor (GP): Stub - effects bypass
# Encode Processor (EP): Stub - direct mixbin passthrough

add_library(xbox_apu STATIC
    apu_core.c
    apu_vp.c
    apu_dsp.c
    apu_mmio_hook.c
    apu_xaudio2.c
    apu_wav.c
)

target_include_directories(xbox_apu PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

# qemu_shim.h lives in nv2a/ - shared QEMU type abstraction
target_include_directories(xbox_apu PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../nv2a
)

if(MSVC)
    target_compile_options(xbox_apu PRIVATE
        /W3
        /wd4244  # conversion warnings (float/double/int)
        /wd4146  # unary minus on unsigned
        /wd4267  # size_t to int conversion
    )
    target_compile_definitions(xbox_apu PRIVATE
        _CRT_SECURE_NO_WARNINGS
        _USE_MATH_DEFINES
    )
endif()

if(WIN32)
    # xaudio2_8 for XAudio2Create, which apu_xaudio2.c calls directly.
    # It was missing: nothing had ever referenced this library from a linked
    # target, so the archive was built and never pulled in, and the first
    # target to actually call into the APU failed at link with an undefined
    # XAudio2Create rather than at build time here.
    target_link_libraries(xbox_apu PRIVATE platform kernel32 winmm xaudio2_8 ole32)
else()
    # POSIX (macOS, Linux): platform layer (Win32 primitives on POSIX), an SDL
    # audio device, and libm.
    #
    # Exactly one SDL audio backend is compiled, and SDL3 wins when configure
    # can find it. The reason to choose at build time rather than ship both:
    # SDL2 and SDL3 export the same symbol names with different contracts, so
    # a process that links both binds every caller to whichever the linker
    # sees first. Under SDL3 the SDL2 backend fails quietly -- SDL_InitSubSystem
    # returns true on success in SDL3 and 0 on success in SDL2, so a working
    # device read as a failure and printed "audio init failed:" with no reason.
    # A GPU back end on SDL3 therefore has to bring the audio device along.
    find_package(SDL3 CONFIG QUIET)
    if(NOT SDL3_FOUND AND NOT TARGET SDL3::SDL3)
        find_path(SDL3_INCLUDE_DIR SDL3/SDL.h)
        find_library(SDL3_LIBRARY NAMES SDL3 libSDL3)
        if(SDL3_INCLUDE_DIR AND SDL3_LIBRARY)
            set(SDL3_FOUND TRUE)
        endif()
    endif()
    if(SDL3_FOUND OR TARGET SDL3::SDL3)
        target_sources(xbox_apu PRIVATE apu_sdl3.c)
        if(TARGET SDL3::SDL3)
            target_link_libraries(xbox_apu PRIVATE platform SDL3::SDL3 m)
        else()
            target_link_libraries(xbox_apu PRIVATE platform ${SDL3_LIBRARY} m)
            target_include_directories(xbox_apu PRIVATE ${SDL3_INCLUDE_DIR})
        endif()
    else()
        target_sources(xbox_apu PRIVATE apu_sdl2.c)
        find_package(SDL2 REQUIRED)
        target_link_libraries(xbox_apu PRIVATE platform SDL2::SDL2 m)
    endif()
endif()
