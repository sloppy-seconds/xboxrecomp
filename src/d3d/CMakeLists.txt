# Xbox D3D8 Compatibility Layer
#   _WIN32 -> backed by Direct3D 11 (d3d8_*.c, d3d8_combiners.c, d3d8_vsh.c)
#   POSIX  -> backed by OpenGL 3.3 core via SDL2 + libepoxy (d3d8_gl.c)

if(WIN32 AND NOT RECOMP_NO_SDL2)
    add_library(xbox_d3d8 STATIC
        d3d8_device.c
        d3d8_gamma.c
        d3d8_resources.c
        d3d8_shaders.c
        d3d8_states.c
        d3d8_combiners.c
        d3d8_vsh.c
    )
    target_link_libraries(xbox_d3d8 PUBLIC platform d3d11 dxgi dxguid d3dcompiler)

    # Offline smoke test for the pure format layer (no D3D11 device needed).
    add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/d3d8_smoke
                     ${CMAKE_CURRENT_BINARY_DIR}/d3d8_smoke)
else()
    # RECOMP_NO_SDL2: the client renders (on Windows too, instead of D3D11).
    if(RECOMP_NO_SDL2)
        # d3d8_gl.c is the PC COM IDirect3DDevice8 back end on SDL2 + OpenGL.
        # A title that calls the flat Xbox D3D8 entry points never reaches it,
        # and building it here would put a second SDL into a binary that is
        # trying not to have two. Keep the name as an empty interface target so
        # the include path below and the `if(TARGET xbox_d3d8)` guards
        # elsewhere keep working with nothing behind them.
        add_library(xbox_d3d8 INTERFACE)
        set(xbox_d3d8_is_interface TRUE)
        # The headers still describe the Xbox D3D8 surface that the rest of the
        # runtime includes, so the include path has to survive even with no
        # library behind it. INTERFACE libraries take only INTERFACE visibility.
        target_include_directories(xbox_d3d8 INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})
    else()
        add_library(xbox_d3d8 STATIC
            d3d8_gl.c
        )
        find_package(SDL2 REQUIRED)
        find_package(PkgConfig REQUIRED)
        pkg_check_modules(EPOXY REQUIRED epoxy)
        target_include_directories(xbox_d3d8 PRIVATE ${EPOXY_INCLUDE_DIRS})
        # EPOXY_LINK_LIBRARIES, not EPOXY_LIBRARIES: the latter is the bare name
        # `epoxy`, which only resolves if EPOXY_LIBRARY_DIRS happens to be on the
        # link path. That holds for the top-level build and not when this is pulled
        # in via add_subdirectory from tests/, where the link fails with
        # "library 'epoxy' not found". The _LINK_LIBRARIES form is absolute paths.
        target_link_libraries(xbox_d3d8 PUBLIC platform SDL2::SDL2 ${EPOXY_LINK_LIBRARIES})
    endif()
endif()

# An interface target (SDL2 excluded) accepts only INTERFACE visibility, so the
# shared settings below apply only when there is a real library behind the name.
if(NOT xbox_d3d8_is_interface)
    target_include_directories(xbox_d3d8 PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

    if(MSVC)
        target_compile_options(xbox_d3d8 PRIVATE /W4 /O2)
    else()
        target_compile_options(xbox_d3d8 PRIVATE -Wall -Wextra -Wno-unused-parameter -O2)
    endif()
endif()
