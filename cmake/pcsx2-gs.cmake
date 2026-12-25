# The graphics part of PCSX2 (pcsx2-gs, GPL-3.0-or-later) as the static library ps2pcsx2gs.
# Included only with -DPS2_GS_PCSX2=ON. What was taken and changed: pcsx2-gs/CHANGES.txt.

set(GSP "${CMAKE_SOURCE_DIR}/pcsx2-gs")
set(GSP_SHIM "${CMAKE_SOURCE_DIR}/runtime/src/gs/pcsx2")
# Vulkan compiles its shaders with the shaderc library, loaded when the renderer opens: libshaderc_shared.so.1 or Debian's and Ubuntu's
# libshaderc.so.1 (a system package on Linux; SteamOS has it), shaderc_shared.dll next to ps2run.exe on Windows.
option(PS2_GS_PCSX2_VULKAN "PCSX2 graphics: build the Vulkan renderer" ON)

find_package(Threads REQUIRED)

# Flags every part is compiled with; PCSX2's own (its pcsx2/CMakeLists.txt, cmake/BuildParameters.cmake).
add_library(ps2pcsx2gs_flags INTERFACE)
target_include_directories(ps2pcsx2gs_flags INTERFACE
    "${GSP_SHIM}/include" "${GSP}" "${GSP}/pcsx2" "${GSP}/3rdparty/include" "${GSP}/3rdparty/fmt/include" "${GSP}/3rdparty/fast_float/include")
target_compile_definitions(ps2pcsx2gs_flags INTERFACE PCSX2_GS_LIBRARY)
target_compile_options(ps2pcsx2gs_flags INTERFACE
    -fno-exceptions -fno-strict-aliasing -ffp-contract=fast -w
    -include "${GSP}/pcsx2/PrecompiledHeader.h")
if(WIN32)
    target_include_directories(ps2pcsx2gs_flags INTERFACE "${GSP}/3rdparty/winwil/include" "${GSP}/3rdparty/d3d12memalloc/include")
    target_compile_definitions(ps2pcsx2gs_flags INTERFACE
        UNICODE _UNICODE WINVER=0x0A00 _WIN32_WINNT=0x0A00 NTDDI_VERSION=0x0A00000C WIN32_LEAN_AND_MEAN NOMINMAX WIL_SUPPRESS_EXCEPTIONS)
else()
    target_compile_definitions(ps2pcsx2gs_flags INTERFACE __POSIX__)
endif()
if(PS2_GS_PCSX2_VULKAN)
    target_include_directories(ps2pcsx2gs_flags INTERFACE "${GSP}/3rdparty/vulkan/include" "${GSP}/shaderc/include")
    target_compile_definitions(ps2pcsx2gs_flags INTERFACE ENABLE_VULKAN)
    if(UNIX AND NOT APPLE)
        # Only the headers: the window belongs to SDL, the Vulkan driver does the rest.
        find_path(PS2_X11_HEADERS X11/Xlib.h)
        find_path(PS2_WAYLAND_HEADERS wayland-client.h)
        if(PS2_X11_HEADERS)
            target_compile_definitions(ps2pcsx2gs_flags INTERFACE X11_API)
            # its refresh rate question would need libXrandr
            set_source_files_properties("${GSP}/common/WindowInfo.cpp" PROPERTIES COMPILE_OPTIONS -UX11_API)
        endif()
        if(PS2_WAYLAND_HEADERS)
            target_compile_definitions(ps2pcsx2gs_flags INTERFACE WAYLAND_API)
        endif()
        if(NOT PS2_X11_HEADERS AND NOT PS2_WAYLAND_HEADERS)
            message(WARNING "PCSX2 graphics: no X11 and no Wayland headers, the Vulkan renderer can only draw without a window")
        endif()
    endif()
endif()

# Links the library into a program, every file of it and in the order below (as PCSX2 does): the files compiled for AVX and AVX2 bring their own
# copies of small inline functions, the linker keeps the first copy it meets, and that has to be the one every processor can run
# (tests/pcsx2_gs_isa.py checks it). Never link ps2pcsx2gs with a plain target_link_libraries.
function(ps2_link_pcsx2_gs target)
    add_dependencies(${target} ps2pcsx2gs)
    target_include_directories(${target} PRIVATE "${CMAKE_SOURCE_DIR}/runtime/src")
    if(APPLE)
        target_link_libraries(${target} PRIVATE "-Wl,-force_load,$<TARGET_FILE:ps2pcsx2gs>")
    else()
        target_link_libraries(${target} PRIVATE -Wl,--whole-archive "$<TARGET_FILE:ps2pcsx2gs>" -Wl,--no-whole-archive)
    endif()
    target_link_libraries(${target} PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
    if(WIN32)
        target_link_libraries(${target} PRIVATE d3d11 d3d12 dxgi dxguid d3dcompiler dwmapi winmm ole32 shell32 pathcch synchronization version)
    endif()
    set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS "$<TARGET_FILE:ps2pcsx2gs>")
endfunction()

# Built earlier, once for all games (scripts/runtime.sh): link that file and compile nothing here.
set(PS2_GS_LIB "" CACHE FILEPATH "libps2pcsx2gs.a built earlier from this source tree; a game links it instead of compiling PCSX2's graphics part again")
if(PS2_GS_LIB)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64|X86_64)$")
        target_compile_definitions(ps2pcsx2gs_flags INTERFACE _M_X86=1)
    endif()
    add_library(ps2pcsx2gs STATIC IMPORTED)
    set_target_properties(ps2pcsx2gs PROPERTIES IMPORTED_LOCATION "${PS2_GS_LIB}")
    return()
endif()

# These files are compiled once per instruction set on x86-64; the program picks one at start (MultiISA.cpp).
set(GSP_ISA_SOURCES
    GS/GSBlock.cpp
    GS/GSLocalMemoryMultiISA.cpp
    GS/GSXXH.cpp
    GS/Renderers/Common/GSVertexTraceFMM.cpp
    GS/Renderers/HW/GSRendererHWMultiISA.cpp
    GS/Renderers/SW/GSDrawScanline.cpp
    GS/Renderers/SW/GSRasterizer.cpp
    GS/Renderers/SW/GSRendererSW.cpp)
list(TRANSFORM GSP_ISA_SOURCES PREPEND "${GSP}/pcsx2/")

set(GSP_SOURCES
    Pcsx2Config.cpp
    GS/GS.cpp
    GS/GSClut.cpp
    GS/GSDrawingContext.cpp
    GS/GSDrawingEnvironment.cpp
    GS/GSDump.cpp
    GS/GSLocalMemory.cpp
    GS/GSPerfMon.cpp
    GS/GSRingHeap.cpp
    GS/GSState.cpp
    GS/GSTables.cpp
    GS/GSUtil.cpp
    GS/GSVector.cpp
    GS/MultiISA.cpp
    GS/Renderers/Common/GSDevice.cpp
    GS/Renderers/Common/GSDirtyRect.cpp
    GS/Renderers/Common/GSRenderer.cpp
    GS/Renderers/Common/GSTexture.cpp
    GS/Renderers/Common/GSVertexTrace.cpp
    GS/Renderers/HW/GSHwHack.cpp
    GS/Renderers/HW/GSRendererHW.cpp
    GS/Renderers/HW/GSTextureCache.cpp
    GS/Renderers/HW/GSTextureReplacementLoaders.cpp
    GS/Renderers/HW/GSTextureReplacements.cpp
    GS/Renderers/Null/GSRendererNull.cpp
    GS/Renderers/SW/GSTextureCacheSW.cpp)
set(GSP_SHADERS shaders/common/ffx_a.h shaders/common/ffx_cas.h)
if(WIN32)
    foreach(name cas.hlsl convert.fx imgui.fx interlace.fx merge.fx present.fx shadeboost.fx tfx.fx)
        list(APPEND GSP_SHADERS shaders/dx11/${name})
    endforeach()
    list(APPEND GSP_SOURCES
        GS/Renderers/DX11/D3D.cpp GS/Renderers/DX11/D3D11ShaderCache.cpp GS/Renderers/DX11/GSDevice11.cpp GS/Renderers/DX11/GSTexture11.cpp
        GS/Renderers/DX12/D3D12Builders.cpp GS/Renderers/DX12/D3D12DescriptorHeapManager.cpp GS/Renderers/DX12/D3D12ShaderCache.cpp
        GS/Renderers/DX12/D3D12StreamBuffer.cpp GS/Renderers/DX12/GSDevice12.cpp GS/Renderers/DX12/GSTexture12.cpp)
endif()
if(PS2_GS_PCSX2_VULKAN)
    foreach(name cas.glsl convert.glsl imgui.glsl interlace.glsl merge.glsl present.glsl shadeboost.glsl tfx.glsl)
        list(APPEND GSP_SHADERS shaders/vulkan/${name})
    endforeach()
    list(APPEND GSP_SOURCES
        GS/Renderers/Vulkan/GSDeviceVK.cpp GS/Renderers/Vulkan/GSTextureVK.cpp GS/Renderers/Vulkan/VKBuilders.cpp GS/Renderers/Vulkan/VKLoader.cpp
        GS/Renderers/Vulkan/VKShaderCache.cpp GS/Renderers/Vulkan/VKStreamBuffer.cpp GS/Renderers/Vulkan/VKSwapChain.cpp GS/Renderers/Vulkan/vk_mem_alloc.cpp)
endif()
list(TRANSFORM GSP_SOURCES PREPEND "${GSP}/pcsx2/")

set(GSP_COMMON
    AlignedMalloc.cpp Assertions.cpp Console.cpp DynamicLibrary.cpp Error.cpp FileSystem.cpp HostSys.cpp MD5Digest.cpp ReadbackSpinManager.cpp Semaphore.cpp
    SettingsWrapper.cpp SmallString.cpp StringUtil.cpp TextureDecompress.cpp Timer.cpp WindowInfo.cpp)
if(WIN32)
    list(APPEND GSP_COMMON Windows/WinThreads.cpp)
else()
    list(APPEND GSP_COMMON Linux/LnxThreads.cpp)
endif()
list(TRANSFORM GSP_COMMON PREPEND "${GSP}/common/")

set(GSP_SHADER_CPP "${CMAKE_BINARY_DIR}/pcsx2_gs_shaders.cpp")
set(GSP_SHADER_PATHS ${GSP_SHADERS})
list(TRANSFORM GSP_SHADER_PATHS PREPEND "${GSP}/bin/resources/")
string(REPLACE ";" "," GSP_SHADER_LIST "${GSP_SHADERS}")
add_custom_command(OUTPUT "${GSP_SHADER_CPP}"
    COMMAND ${CMAKE_COMMAND} -DROOT=${GSP}/bin/resources -DFILES=${GSP_SHADER_LIST} -DOUT=${GSP_SHADER_CPP} -P ${CMAKE_SOURCE_DIR}/cmake/pcsx2-gs-shaders.cmake
    DEPENDS ${GSP_SHADER_PATHS} "${CMAKE_SOURCE_DIR}/cmake/pcsx2-gs-shaders.cmake" VERBATIM)

add_library(ps2pcsx2gs STATIC ${GSP_SOURCES} ${GSP_COMMON} "${GSP}/3rdparty/fmt/src/format.cc" "${GSP_SHADER_CPP}" "${GSP_SHIM}/shim.cpp" "${GSP_SHIM}/wire.cpp" "${GSP_SHIM}/game_list.cpp"
    "${GSP_SHIM}/panel.cpp")
if(WIN32)
    target_sources(ps2pcsx2gs PRIVATE "${GSP}/3rdparty/d3d12memalloc/src/D3D12MemAlloc.cpp")
endif()
target_link_libraries(ps2pcsx2gs PRIVATE ps2pcsx2gs_flags)
target_include_directories(ps2pcsx2gs PRIVATE "${CMAKE_SOURCE_DIR}/runtime/src" "${CMAKE_SOURCE_DIR}/runtime/include")

if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64|X86_64)$")
    target_compile_definitions(ps2pcsx2gs_flags INTERFACE _M_X86=1)
    target_compile_definitions(ps2pcsx2gs PRIVATE MULTI_ISA_SHARED_COMPILATION)
    target_compile_options(ps2pcsx2gs PRIVATE -msse4.1 -mfxsr)
    set(GSP_TEST_FLAGS -msse4.1 -mfxsr)
    set(GSP_FLAGS_sse4 -msse4.1 -mfxsr -mtune=nehalem)
    set(GSP_FLAGS_avx -march=sandybridge -mtune=sandybridge)
    set(GSP_FLAGS_avx2 -march=haswell -mtune=haswell)
    set(first 1)
    foreach(isa sse4 avx avx2)
        add_library(ps2pcsx2gs_${isa} OBJECT ${GSP_ISA_SOURCES})
        target_link_libraries(ps2pcsx2gs_${isa} PRIVATE ps2pcsx2gs_flags)
        target_compile_definitions(ps2pcsx2gs_${isa} PRIVATE MULTI_ISA_UNSHARED_COMPILATION=isa_${isa} MULTI_ISA_IS_FIRST=${first})
        target_compile_options(ps2pcsx2gs_${isa} PRIVATE ${GSP_FLAGS_${isa}})
        target_sources(ps2pcsx2gs PRIVATE $<TARGET_OBJECTS:ps2pcsx2gs_${isa}>)
        set(first 0)
    endforeach()
else()
    target_sources(ps2pcsx2gs PRIVATE ${GSP_ISA_SOURCES})
endif()

if(WIN32)
    file(GLOB GSP_DX "${GSP}/pcsx2/GS/Renderers/DX1[12]/*.cpp")
    set_source_files_properties(${GSP_DX} PROPERTIES COMPILE_OPTIONS "-include;${GSP_SHIM}/include/mingw_extra.h")
endif()

# Opens the library without a game: tests/pcsx2_gs.cpp. (tests/pcsx2_alone.cpp stands in for the runtime.)
add_executable(ps2pcsx2gstest EXCLUDE_FROM_ALL tests/pcsx2_gs.cpp tests/pcsx2_alone.cpp)
target_include_directories(ps2pcsx2gstest PRIVATE runtime/include)
target_link_libraries(ps2pcsx2gstest PRIVATE ps2pcsx2gs_flags)
ps2_link_pcsx2_gs(ps2pcsx2gstest)
target_compile_options(ps2pcsx2gstest PRIVATE ${GSP_TEST_FLAGS})
if(UNIX AND NOT APPLE)
    find_package(SDL2 QUIET)
    if(TARGET SDL2::SDL2)  # --hidden-window
        target_link_libraries(ps2pcsx2gstest PRIVATE SDL2::SDL2)
        target_compile_definitions(ps2pcsx2gstest PRIVATE HIDDEN_WINDOW)
    endif()
endif()

# PCSX2's fixes for single games, without a game and without a graphics card: tests/pcsx2_list.cpp (the generator: tests/pcsx2_list.py).
add_executable(ps2pcsx2listtest EXCLUDE_FROM_ALL tests/pcsx2_list.cpp tests/pcsx2_alone.cpp)
target_include_directories(ps2pcsx2listtest PRIVATE runtime/include)
target_link_libraries(ps2pcsx2listtest PRIVATE ps2pcsx2gs_flags)
ps2_link_pcsx2_gs(ps2pcsx2listtest)
target_compile_options(ps2pcsx2listtest PRIVATE ${GSP_TEST_FLAGS})
