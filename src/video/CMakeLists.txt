# Shared FMV player: Media Foundation decode onto a D3D8 texture.
add_library(xbox_video STATIC
    video_player.c
    video_pump.c
    fb_present.c
)
target_include_directories(xbox_video PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/..
)
# xbox_input: the windows record keys in its key table (keyboard.c).
# xbox_nv2a: the window scans out the PVIDEO overlay (nv2a_mmio_hook.c).
target_link_libraries(xbox_video PUBLIC xbox_input xbox_nv2a)
if(TARGET xbox_d3d8)
    target_link_libraries(xbox_video PUBLIC xbox_d3d8)
endif()
if(WIN32)
    # gpu_present.c: the framebuffer window's D3D11 presenter.
    target_sources(xbox_video PRIVATE gpu_present.c)
    target_link_libraries(xbox_video PUBLIC mfplat mfreadwrite mfuuid mf ole32
                          d3d11 dxgi dxguid d3dcompiler)
else()
    # The framebuffer window on POSIX hosts: SDL2, on the process main thread
    # (fb_present_sdl.c), which then also pumps the events the game
    # controllers are read from.
    #
    # A client that owns its own window on SDL3 sets RECOMP_NO_SDL2_WINDOW and
    # leaves SDL2 out of the link. That is not tidiness: SDL2 and SDL3 export
    # the same symbol names with different contracts, so a binary that links
    # both binds every caller to whichever the linker sees first, and the
    # loser fails without a message. Leaving both in means the window nobody
    # uses decides whether the audio device opens.
    if(RECOMP_NO_SDL2_WINDOW OR RECOMP_NO_SDL2)
        # The six entry points fb_present_sdl.c would have provided come from
        # the client, which owns the window now.
        message(STATUS "xbox_video: SDL2 window disabled (client owns the window)")
    else()
        find_package(SDL2 REQUIRED)
        target_sources(xbox_video PRIVATE fb_present_sdl.c)
        target_link_libraries(xbox_video PUBLIC SDL2::SDL2)
    endif()
endif()
