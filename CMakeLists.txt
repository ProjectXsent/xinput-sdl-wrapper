cmake_minimum_required(VERSION 3.20)
project(xinput_sdl3_wrapper CXX C)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

option(XINPUT_SHARED_SDL3 "Link against SDL3.dll instead of building SDL3 into the proxy" OFF)

if(SDL3_ROOT)
    # Prebuilt SDL3 development package, such as SDL3-devel-x.y.z-VC.
    file(TO_CMAKE_PATH "${SDL3_ROOT}" SDL3_ROOT)
    get_filename_component(SDL3_ROOT "${SDL3_ROOT}" ABSOLUTE BASE_DIR "${CMAKE_SOURCE_DIR}")
    find_package(SDL3 REQUIRED CONFIG PATHS "${SDL3_ROOT}" NO_DEFAULT_PATH)
    if(NOT XINPUT_SHARED_SDL3 AND NOT TARGET SDL3::SDL3-static)
        message(STATUS "This SDL3 package has no static library: linking against SDL3.dll")
        set(XINPUT_SHARED_SDL3 ON)
    endif()
else()
    if(XINPUT_SHARED_SDL3)
        set(SDL_SHARED ON CACHE BOOL "" FORCE)
        set(SDL_STATIC OFF CACHE BOOL "" FORCE)
    else()
        set(SDL_SHARED OFF CACHE BOOL "" FORCE)
        set(SDL_STATIC ON CACHE BOOL "" FORCE)
    endif()
    set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)

    if(EXISTS "${CMAKE_SOURCE_DIR}/ThirdParty/SDL3/CMakeLists.txt")
        add_subdirectory(ThirdParty/SDL3 EXCLUDE_FROM_ALL)
    elseif(EXISTS "${CMAKE_SOURCE_DIR}/ThirdParty/SDL/CMakeLists.txt")
        add_subdirectory(ThirdParty/SDL EXCLUDE_FROM_ALL)
    else()
        message(FATAL_ERROR "Put the SDL3 source in ThirdParty/SDL3, or pass -DSDL3_ROOT=<VC development package>")
    endif()
endif()

if(XINPUT_SHARED_SDL3)
    set(SDL3_TARGET SDL3::SDL3-shared)
else()
    set(SDL3_TARGET SDL3::SDL3-static)
endif()

set(MINHOOK_ROOT "${CMAKE_SOURCE_DIR}/ThirdParty/MinHook" CACHE PATH "MinHook source tree")
if(NOT EXISTS "${MINHOOK_ROOT}/include/MinHook.h")
    message(FATAL_ERROR "MinHook not found at ${MINHOOK_ROOT}")
endif()
if(CMAKE_SIZEOF_VOID_P EQUAL 8)
    set(MINHOOK_HDE "${MINHOOK_ROOT}/src/hde/hde64.c")
else()
    set(MINHOOK_HDE "${MINHOOK_ROOT}/src/hde/hde32.c")
endif()
add_library(minhook STATIC
    "${MINHOOK_ROOT}/src/buffer.c"
    "${MINHOOK_ROOT}/src/hook.c"
    "${MINHOOK_ROOT}/src/trampoline.c"
    "${MINHOOK_HDE}")
target_include_directories(minhook PUBLIC "${MINHOOK_ROOT}/include")

add_library(xinput1_3 SHARED src/dllmain.cpp src/pad.cpp src/spoof.cpp src/exports.def)
target_link_libraries(xinput1_3 PRIVATE ${SDL3_TARGET} minhook user32 dxguid ole32 oleaut32)
target_compile_definitions(xinput1_3 PRIVATE UNICODE _UNICODE)
set_target_properties(xinput1_3 PROPERTIES PREFIX "")
if(MINGW)
    target_link_options(xinput1_3 PRIVATE -static)
endif()

if(XINPUT_SHARED_SDL3)
    # Put SDL3.dll beside the proxy so both can be copied together.
    add_custom_command(TARGET xinput1_3 POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_FILE:SDL3::SDL3-shared> $<TARGET_FILE_DIR:xinput1_3>)
endif()
