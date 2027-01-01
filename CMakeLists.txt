cmake_minimum_required(VERSION 3.20)
project(ps2-native-recomp CXX)

# Only clang builds the project (Clang, AppleClang, llvm-mingw; emcc is clang too): the vector units use clang builtins such as
# __builtin_elementwise_min and __builtin_reduce_or (ps2/vu_ops.hpp) that GCC and MSVC lack. Stop here with a clear message
# instead of hundreds of compile errors later. scripts/cxx.sh finds a clang++.
if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "ps2-native-recomp needs clang++ (Clang, AppleClang, llvm-mingw or Emscripten's emcc), but the C++ compiler "
        "is ${CMAKE_CXX_COMPILER_ID} (${CMAKE_CXX_COMPILER}). The code uses clang builtins that other compilers lack. "
        "Install clang and configure again with -DCMAKE_CXX_COMPILER=clang++ in a new build folder (scripts/cxx.sh picks one).")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(PS2_GENERATED "" CACHE PATH "Folder with the C++ generated for a game")
set(PS2_RUNTIME_LIB "" CACHE FILEPATH "libps2runtime.a built earlier from this source tree (scripts/runtime.sh); a game links it instead of compiling the runtime again")

# ps2run.exe with no DLL next to it (SDL2 and winpthread linked in): the single-file pack (scripts/extract_disc.py bundle). The normal Windows build
# keeps SDL2.dll beside the program.
option(PS2_NETPLAY "Build experimental librats netplay and session discovery" OFF)
option(PS2_WIN_STATIC "Link ps2run.exe fully static, for the single-file pack" OFF)
option(PS2_REQUIRE_SDL2 "Require SDL2 for a playable native runner" OFF)
option(PS2_GS_PCSX2 "Build PCSX2's graphics part (pcsx2-gs, GPL) and link it into ps2run; PS2_GS=pcsx2 draws with it" OFF)
option(PS2_PRESENT_CAPTURE "Windows, tests: let ps2run save the pictures it presents (tests/present_capture.hpp)" OFF)

if(PS2_REQUIRE_SDL2 AND NOT EMSCRIPTEN)
    if(WIN32)
        list(APPEND CMAKE_PREFIX_PATH "${CMAKE_SOURCE_DIR}/third_party/sdl2")
        set(SDL2_NO_MWINDOWS ON)
    endif()
    find_package(SDL2 QUIET)
    if(NOT TARGET SDL2::SDL2 AND UNIX AND NOT CMAKE_CROSSCOMPILING AND NOT CMAKE_DISABLE_FIND_PACKAGE_SDL2)
        find_program(SDL2_CONFIG_EXECUTABLE NAMES sdl2-config)
        if(SDL2_CONFIG_EXECUTABLE)
            execute_process(COMMAND "${SDL2_CONFIG_EXECUTABLE}" --cflags
                RESULT_VARIABLE SDL2_CFLAGS_STATUS OUTPUT_VARIABLE SDL2_CFLAGS OUTPUT_STRIP_TRAILING_WHITESPACE)
            execute_process(COMMAND "${SDL2_CONFIG_EXECUTABLE}" --libs
                RESULT_VARIABLE SDL2_LIBS_STATUS OUTPUT_VARIABLE SDL2_LIBS OUTPUT_STRIP_TRAILING_WHITESPACE)
            if(SDL2_CFLAGS_STATUS STREQUAL "0" AND SDL2_LIBS_STATUS STREQUAL "0" AND SDL2_LIBS)
                separate_arguments(SDL2_CFLAGS_LIST NATIVE_COMMAND "${SDL2_CFLAGS}")
                separate_arguments(SDL2_LIBS_LIST NATIVE_COMMAND "${SDL2_LIBS}")
                include(CheckCXXSourceCompiles)
                set(PS2_SAVED_REQUIRED_FLAGS "${CMAKE_REQUIRED_FLAGS}")
                set(PS2_SAVED_REQUIRED_LIBRARIES "${CMAKE_REQUIRED_LIBRARIES}")
                set(CMAKE_REQUIRED_FLAGS "${CMAKE_REQUIRED_FLAGS} ${SDL2_CFLAGS}")
                set(CMAKE_REQUIRED_LIBRARIES ${SDL2_LIBS_LIST})
                unset(PS2_SDL2_CONFIG_WORKS CACHE)
                check_cxx_source_compiles("#include <SDL.h>\nint main() { SDL_Init(0); SDL_Quit(); }" PS2_SDL2_CONFIG_WORKS)
                set(CMAKE_REQUIRED_FLAGS "${PS2_SAVED_REQUIRED_FLAGS}")
                set(CMAKE_REQUIRED_LIBRARIES "${PS2_SAVED_REQUIRED_LIBRARIES}")
                if(PS2_SDL2_CONFIG_WORKS)
                    add_library(SDL2::SDL2 INTERFACE IMPORTED)
                    set_target_properties(SDL2::SDL2 PROPERTIES
                        INTERFACE_COMPILE_OPTIONS "${SDL2_CFLAGS_LIST}"
                        INTERFACE_LINK_LIBRARIES "${SDL2_LIBS_LIST}")
                    set(SDL2_FOUND TRUE)
                endif()
            endif()
        endif()
    endif()
    if(NOT SDL2_FOUND OR NOT TARGET SDL2::SDL2)
        message(FATAL_ERROR "SDL2 development files were not found or are unusable. Install or repair the SDL2 development package and run scripts/setup.sh --native-only again. On SteamOS the package is sdl2; check that its headers and libraries are installed.")
    endif()
endif()

if(WIN32)
    add_link_options(-static-libgcc -static-libstdc++)
    if(PS2_WIN_STATIC)
        add_link_options(-static)
    endif()
endif()

if(EMSCRIPTEN)
    add_compile_options(-msimd128 -mtail-call -fwasm-exceptions -sWASM_LEGACY_EXCEPTIONS=0 -pthread)
    add_link_options(-msimd128 -mtail-call -fwasm-exceptions -sWASM_LEGACY_EXCEPTIONS=0 -pthread)
endif()

if(PS2_GS_PCSX2 AND NOT EMSCRIPTEN)
    include(cmake/pcsx2-gs.cmake)
    # its failed checks when the graphics device is lost, no graphics card needed: ninja ps2pcsx2losslogtest
    add_executable(ps2pcsx2losslogtest EXCLUDE_FROM_ALL tests/pcsx2_loss_log.cpp tests/pcsx2_alone.cpp)
    target_include_directories(ps2pcsx2losslogtest PRIVATE runtime/src runtime/include)
    target_link_libraries(ps2pcsx2losslogtest PRIVATE ps2pcsx2gs_flags)
    ps2_link_pcsx2_gs(ps2pcsx2losslogtest)
    target_compile_options(ps2pcsx2losslogtest PRIVATE ${GSP_TEST_FLAGS})
    # big textures while a film plays, drawn from memory that changes (needs a graphics device): ninja ps2pcsx2fmvcachetest
    add_executable(ps2pcsx2fmvcachetest EXCLUDE_FROM_ALL tests/pcsx2_fmv_cache.cpp tests/pcsx2_alone.cpp)
    target_include_directories(ps2pcsx2fmvcachetest PRIVATE runtime/src runtime/include)
    target_link_libraries(ps2pcsx2fmvcachetest PRIVATE ps2pcsx2gs_flags)
    ps2_link_pcsx2_gs(ps2pcsx2fmvcachetest)
    target_compile_options(ps2pcsx2fmvcachetest PRIVATE ${GSP_TEST_FLAGS})
endif()

if(NOT EMSCRIPTEN)
    add_executable(eerecomp
        recomp/main.cpp
        recomp/r5900.cpp
        recomp/elf.cpp
        recomp/analysis.cpp
        recomp/codegen.cpp
        recomp/eerecomp_gen.cpp
        recomp/snr2.cpp)
    target_include_directories(eerecomp PRIVATE runtime/include)
    target_compile_options(eerecomp PRIVATE -Wall -Wextra)

    add_executable(vujit_dump recomp/vujit_dump.cpp runtime/src/vu_jit.cpp)
    target_include_directories(vujit_dump PRIVATE runtime/include runtime/src)
    add_executable(vurecomp recomp/vurecomp.cpp recomp/vurecomp_gen.cpp)
    target_include_directories(vurecomp PRIVATE runtime/include)
    target_compile_options(vurecomp PRIVATE -Wall -Wextra)

    # chdunpack: unpacks a .chd disc image on all cores (recomp/chdunpack/). scripts/port.sh uses it when it is built and
    # falls back to scripts/chd.py when it is not. Plain C++20, no libraries; on Windows linked static so it needs no DLL of the compiler.
    find_package(Threads REQUIRED)

    if(PS2_NETPLAY)
        # Netplay room discovery and peer transport use librats: encrypted/authenticated
        # P2P channels, mDNS on a LAN, and Mainline DHT across the Internet. Pin a
        # known release so the build does not silently change when upstream master moves.
        include(FetchContent)
        set(RATS_BUILD_CLIENT OFF CACHE BOOL "" FORCE)
        set(RATS_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
        set(RATS_BUILD_TESTS OFF CACHE BOOL "" FORCE)
        set(RATS_BINDINGS OFF CACHE BOOL "" FORCE)
        set(RATS_SHARED_LIBRARY OFF CACHE BOOL "" FORCE)
        set(RATS_STATIC_LIBRARY ON CACHE BOOL "" FORCE)
        set(RATS_STORAGE OFF CACHE BOOL "" FORCE)
        set(RATS_INSTALL OFF CACHE BOOL "" FORCE)
        set(RATS_VERSION_OVERRIDE 3.0.8 CACHE STRING "" FORCE)
        FetchContent_Declare(librats
            GIT_REPOSITORY https://github.com/librats/librats.git
            GIT_TAG a1c29143a8cd82bb43a3b3067410121cfea207b1) # 3.0.8
        FetchContent_MakeAvailable(librats)

        function(ps2_link_librats target)
            target_compile_definitions(${target} PRIVATE PS2_NETPLAY)
            target_link_libraries(${target} PRIVATE rats)
            if(WIN32)
                target_link_libraries(${target} PRIVATE ws2_32 iphlpapi bcrypt advapi32)
            endif()
        endfunction()
    endif()

    add_executable(chdunpack recomp/chdunpack/chdunpack.cpp recomp/chdunpack/codecs.cpp recomp/chdunpack/flac.cpp recomp/chdunpack/zstd.cpp
        runtime/src/inflate.cpp)
    target_include_directories(chdunpack PRIVATE runtime/include)  # ps2/inflate.hpp: the deflate decoder it shares with the runner
    target_compile_options(chdunpack PRIVATE -Wall -Wextra)
    target_link_libraries(chdunpack PRIVATE Threads::Threads)
    if(WIN32)
        target_link_options(chdunpack PRIVATE -static)
    endif()
endif()

if(PS2_RUNTIME_LIB AND NOT EMSCRIPTEN)
    set(PS2_PREBUILT ON)
    set(PS2_API INTERFACE)
    add_library(ps2runtime STATIC IMPORTED)
    set_target_properties(ps2runtime PROPERTIES IMPORTED_LOCATION "${PS2_RUNTIME_LIB}")
else()
    set(PS2_PREBUILT OFF)
    set(PS2_API PUBLIC)
    add_library(ps2runtime STATIC
        runtime/src/memory.cpp
        runtime/src/os.cpp
        runtime/src/dispatch.cpp
        runtime/src/code_watch.cpp
        runtime/src/interp.cpp
        runtime/src/ee_tier1.cpp
        recomp/r5900.cpp
        runtime/src/system.cpp
        runtime/src/snapshot_pages.cpp
        runtime/src/snapshot.cpp
        runtime/src/kernel.cpp
        runtime/src/stop_report.cpp
        runtime/src/hw.cpp
        runtime/src/cop.cpp
        runtime/src/disc.cpp
        runtime/src/disc_folder.cpp
        runtime/src/disc_bundle.cpp
        runtime/src/inflate.cpp
        runtime/src/dmac.cpp
        runtime/src/vif.cpp
        runtime/src/vu_micro.cpp
        runtime/src/vu_jit.cpp
        runtime/src/vu_jit_web.cpp
        runtime/src/live_build.cpp
        runtime/src/vu_live.cpp
        runtime/src/ee_live.cpp
        runtime/src/ipu/idct.cpp
        runtime/src/ipu/ipu.cpp
        runtime/src/gs/gs.cpp
        runtime/src/gs/gif.cpp
        runtime/src/gs/queue.cpp
        runtime/src/gs/raster.cpp
        runtime/src/iop/cpu.cpp
        runtime/src/iop/iop_live.cpp
        runtime/src/iop/kernel.cpp
        runtime/src/iop/libs.cpp
        runtime/src/iop/hw.cpp
        runtime/src/iop/spu2.cpp
        runtime/src/iop/usb.cpp
        runtime/src/iop/sio2.cpp
        runtime/src/iop/io.cpp
        runtime/src/iop/cdvd.cpp
        runtime/src/iop/sif.cpp
        runtime/src/iop/romdir.cpp
        runtime/src/iop/mcfs.cpp
        runtime/src/iop/cdvdfsv.cpp)
    target_compile_options(ps2runtime PRIVATE -Wall -Wextra)
    # the interpreter (runtime/src/interp.cpp) decodes with the recompiler's tables
    target_include_directories(ps2runtime PRIVATE recomp)
    if(NOT EMSCRIPTEN)
        # Vector programs the build does not know are compiled while the game runs (runtime/src/vu_live.cpp, docs/vu-live.md): the
        # generator is the one of the vurecomp tool, and the headers its output includes are embedded in the runner.
        target_sources(ps2runtime PRIVATE recomp/vurecomp_gen.cpp)
        # Main processor code that the build does not know is translated, compiled and loaded while the game runs too
        # (runtime/src/ee_live.cpp, docs/ee-live.md): the translator is the one of the eerecomp tool, and the headers its output includes
        # are embedded in the runner as well.
        target_sources(ps2runtime PRIVATE recomp/eerecomp_gen.cpp recomp/codegen.cpp recomp/analysis.cpp recomp/elf.cpp recomp/snr2.cpp)
        foreach(entry "cpu:Cpu" "fpu:Fpu" "vu:Vu" "vu_ops:VuOps" "memory:Memory" "mmi:Mmi" "generated:Generated" "ee_live_abi:EeLiveAbi")
            string(REPLACE ":" ";" pair "${entry}")
            list(GET pair 0 hdr)
            list(GET pair 1 sym)
            set(live_hdr "${CMAKE_BINARY_DIR}/live_hdr_${hdr}.cpp")
            add_custom_command(OUTPUT "${live_hdr}"
                COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_SOURCE_DIR}/runtime/include/ps2/${hdr}.hpp -DOUT=${live_hdr} -DNAME=kLiveHdr${sym} -P ${CMAKE_SOURCE_DIR}/cmake/embed.cmake
                DEPENDS runtime/include/ps2/${hdr}.hpp cmake/embed.cmake VERBATIM)
            target_sources(ps2runtime PRIVATE "${live_hdr}")
        endforeach()
        # the compiler this runner was built with is the last place vu_live.cpp looks for one
        set_property(SOURCE runtime/src/live_build.cpp APPEND PROPERTY COMPILE_DEFINITIONS "PS2_LIVE_DEFAULT_CXX=\"${CMAKE_CXX_COMPILER}\"")
    endif()
endif()
if(NOT WIN32 AND NOT EMSCRIPTEN)
    target_link_libraries(ps2runtime ${PS2_API} ${CMAKE_DL_LIBS})  # vu_live.cpp loads libraries with dlopen
endif()
target_include_directories(ps2runtime ${PS2_API} "${CMAKE_CURRENT_SOURCE_DIR}/runtime/include")

if(NOT EMSCRIPTEN)
    if(PS2_NETPLAY)
        # Peer-to-peer handshake, lobby discovery, input history and rollback replay; no game or generated code needed.
        add_executable(ps2netplaytest EXCLUDE_FROM_ALL tests/netplay.cpp host/netplay.cpp host/lobby.cpp host/lobby_list.cpp host/lobby_meet.cpp)
        target_include_directories(ps2netplaytest PRIVATE runtime/include host)
        target_link_libraries(ps2netplaytest PRIVATE Threads::Threads)
        ps2_link_librats(ps2netplaytest)
        add_executable(ps2lobbytest EXCLUDE_FROM_ALL tests/lobby.cpp host/netplay.cpp host/lobby.cpp host/lobby_list.cpp host/lobby_meet.cpp)
        target_include_directories(ps2lobbytest PRIVATE runtime/include host)
        target_link_libraries(ps2lobbytest PRIVATE Threads::Threads)
        ps2_link_librats(ps2lobbytest)

        # The requests to the list of open games and what the answers mean, without librats (tests/lobby_client.py runs it).
        add_executable(ps2lobbylisttest EXCLUDE_FROM_ALL tests/lobby_list.cpp host/lobby_list.cpp)
        target_include_directories(ps2lobbylisttest PRIVATE host)
        target_link_libraries(ps2lobbylisttest PRIVATE Threads::Threads)

        # The quick-menu session browser, without SDL: selection and pagination. And what a host is told while it waits (lobby_meet.cpp).
        add_executable(ps2lobbyuitest EXCLUDE_FROM_ALL tests/lobby_ui.cpp host/quickmenu.cpp host/lobby_meet.cpp host/lobby_list.cpp)
        target_include_directories(ps2lobbyuitest PRIVATE host)
        target_compile_definitions(ps2lobbyuitest PRIVATE PS2_NETPLAY)
        target_link_libraries(ps2lobbyuitest PRIVATE Threads::Threads)
        ps2_link_librats(ps2lobbyuitest)
    endif()

    # Rollback state must restore the memory card and controller pressure state along with the machine.
    add_executable(ps2rollbackstatetest EXCLUDE_FROM_ALL tests/rollback_state.cpp)
    target_include_directories(ps2rollbackstatetest PRIVATE runtime/src)
    target_link_libraries(ps2rollbackstatetest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2rollbackstatetest PRIVATE synchronization)
    endif()

    # Rewritten EE instructions after FlushCache/iFlushCache, no game needed.
    add_executable(ps2icachetest EXCLUDE_FROM_ALL tests/ee_icache.cpp)
    target_link_libraries(ps2icachetest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2icachetest PRIVATE synchronization)
    endif()
endif()
if(NOT EMSCRIPTEN)
    # Random EE blocks against the interpreter and Clang, and a cold miss with the compiler held back.
    add_executable(ps2eetier1test EXCLUDE_FROM_ALL tests/ee_tier1.cpp host/crash.cpp)
    add_executable(ps2eetier1livetest EXCLUDE_FROM_ALL tests/ee_tier1_live.cpp)
    foreach(target ps2eetier1test ps2eetier1livetest)
        target_include_directories(${target} PRIVATE runtime/src recomp)
        target_link_libraries(${target} PRIVATE ps2runtime Threads::Threads)
        if(WIN32)
            target_link_libraries(${target} PRIVATE synchronization)
        endif()
    endforeach()
    # Interpreted, tier 1 and live-translated code show hardware the same time, made-up code, needs a C++ compiler:
    # ninja ps2eetiercyclestest
    add_executable(ps2eetiercyclestest EXCLUDE_FROM_ALL tests/ee_tier_cycles.cpp)
    target_include_directories(ps2eetiercyclestest PRIVATE runtime/src recomp)
    target_link_libraries(ps2eetiercyclestest PRIVATE ps2runtime Threads::Threads)
    if(WIN32)
        target_link_libraries(ps2eetiercyclestest PRIVATE synchronization)
    endif()
    # The loads, stores and code checks of live-translated code against a plain model of memory, at the levels its libraries are made with (the
    # finished one and the quick one). No game and nothing of the runtime linked: ninja ps2eeliveaccesstest ps2eeliveaccessquicktest
    foreach(level O1 O0)
        set(target ps2eeliveaccesstest)
        if(level STREQUAL "O0")
            set(target ps2eeliveaccessquicktest)
        endif()
        add_executable(${target} EXCLUDE_FROM_ALL tests/ee_live_access.cpp)
        target_include_directories(${target} PRIVATE runtime/include)
        target_compile_options(${target} PRIVATE -${level})
    endforeach()
    # the live translator's check of pointers into a loaded program: its verdicts, and that it is quick (no game needed): ninja ps2liveguesstest
    add_executable(ps2liveguesstest EXCLUDE_FROM_ALL tests/live_guess.cpp)
    target_include_directories(ps2liveguesstest PRIVATE ${CMAKE_SOURCE_DIR})
    target_link_libraries(ps2liveguesstest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2liveguesstest PRIVATE synchronization)
    endif()
    # a boot program that unpacks the game over itself: its own translated units stop serving those addresses (issue 127, no game needed): ninja ps2programunitstest
    add_executable(ps2programunitstest EXCLUDE_FROM_ALL tests/program_units.cpp)
    target_include_directories(ps2programunitstest PRIVATE runtime/src)
    target_link_libraries(ps2programunitstest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2programunitstest PRIVATE synchronization)
    endif()
    # A relocatable module's missing entry, cold and warm lookup, made-up SNR2 and xff2 images, no game needed: ninja ps2dispatchmoduletest
    add_executable(ps2dispatchmoduletest EXCLUDE_FROM_ALL tests/dispatch_module_entry.cpp)
    target_link_libraries(ps2dispatchmoduletest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2dispatchmoduletest PRIVATE synchronization)
    endif()
    # The module lookup remembers its walks and still answers as if it did not: made-up code windows rewritten in every way, a random run
    # against the trace of the lookup before, fifteen faults put in on purpose, no game needed: ninja ps2modulelookuptest
    add_executable(ps2modulelookuptest EXCLUDE_FROM_ALL tests/module_lookup.cpp runtime/src/dispatch.cpp runtime/src/code_watch.cpp)
    target_include_directories(ps2modulelookuptest PRIVATE runtime/src recomp)
    target_compile_definitions(ps2modulelookuptest PRIVATE PS2_DISPATCH_FAULTS PS2_CODE_WATCH_FAULTS)
    target_link_libraries(ps2modulelookuptest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2modulelookuptest PRIVATE synchronization)
    endif()
    # Checks of loaded code that are left out while nobody writes its pages (PS2_CODE_WATCH): real live libraries whose code is changed in every way
    # a game or the runner writes memory, the same answers and cycles with it off, on and in verify, no game needed: ninja ps2codewatchtest
    add_executable(ps2codewatchtest EXCLUDE_FROM_ALL tests/code_watch.cpp runtime/src/dispatch.cpp runtime/src/code_watch.cpp)
    target_include_directories(ps2codewatchtest PRIVATE runtime/src recomp)
    target_compile_definitions(ps2codewatchtest PRIVATE PS2_DISPATCH_FAULTS PS2_CODE_WATCH_FAULTS)
    target_link_libraries(ps2codewatchtest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2codewatchtest PRIVATE synchronization)
    endif()
    # The looks at the code windows find the same with every page read and with only those that somebody may have written (PS2_WINDOW_LOOK,
    # PS2_CODE_WATCH): random writes over windows inside each other, faults put in on purpose, and the time for 13 big windows, no game needed: ninja ps2windowlooktest
    add_executable(ps2windowlooktest EXCLUDE_FROM_ALL tests/window_look.cpp runtime/src/dispatch.cpp runtime/src/code_watch.cpp)
    target_include_directories(ps2windowlooktest PRIVATE runtime/src recomp)
    target_compile_definitions(ps2windowlooktest PRIVATE PS2_DISPATCH_FAULTS PS2_CODE_WATCH_FAULTS)
    target_link_libraries(ps2windowlooktest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2windowlooktest PRIVATE synchronization)
    endif()
    # Fixed-base overlay loaded_at() fail hint keeps repeated misses O(1) without skipping live RAM checks: ninja ps2dispatchfailhinttest
    add_executable(ps2dispatchfailhinttest EXCLUDE_FROM_ALL tests/dispatch_fail_hint.cpp)
    target_include_directories(ps2dispatchfailhinttest PRIVATE runtime/src)
    target_link_libraries(ps2dispatchfailhinttest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2dispatchfailhinttest PRIVATE synchronization)
    endif()
    # dispatch() into a code window keeps no stack per jump (issue #114): made-up window and program code jumping to each other a
    # million times on the emulation thread's 64 MB stack, no game needed: ninja ps2dispatchstacktest
    add_executable(ps2dispatchstacktest EXCLUDE_FROM_ALL tests/dispatch_stack.cpp)
    target_link_libraries(ps2dispatchstacktest PRIVATE ps2runtime Threads::Threads)
    # What the log says when the game jumps to an address without code: made-up code, objects and stacks, and random
    # rubbish in all of them, no game needed: ninja ps2stopreporttest
    add_executable(ps2stopreporttest EXCLUDE_FROM_ALL tests/stop_report.cpp)
    target_include_directories(ps2stopreporttest PRIVATE runtime/src)
    target_link_libraries(ps2stopreporttest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2stopreporttest PRIVATE synchronization)
    endif()
    add_executable(ps2snapshottest EXCLUDE_FROM_ALL tests/snapshot.cpp tests/snapshot_gs.cpp tests/snapshot_iop.cpp)
    target_include_directories(ps2snapshottest PRIVATE runtime/src)
    target_link_libraries(ps2snapshottest PRIVATE ps2runtime Threads::Threads)
    if(WIN32)
        target_link_libraries(ps2dispatchstacktest PRIVATE synchronization)
        target_link_libraries(ps2snapshottest PRIVATE synchronization)
    endif()
    # The optimised library after a quick one serves what the quick one did, a made-up program and code image, needs a C++ compiler on
    # the PATH and takes a minute or two: ninja ps2eeliveupgradetest
    add_executable(ps2eeliveupgradetest EXCLUDE_FROM_ALL tests/ee_live_upgrade.cpp)
    target_link_libraries(ps2eeliveupgradetest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2eeliveupgradetest PRIVATE synchronization)
    endif()
    # A list of start-up routines outside what the build's analysis reached comes in with one stop of the live translator, a made-up
    # program, needs a C++ compiler on the PATH: ninja ps2eelivelisttest
    add_executable(ps2eelivelisttest EXCLUDE_FROM_ALL tests/ee_live_list.cpp)
    target_link_libraries(ps2eelivelisttest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2eelivelisttest PRIVATE synchronization)
    endif()
    # The same code in a window under another image name is served by the translation made before, not translated again (#148),
    # a made-up program and window, needs a C++ compiler on the PATH: ninja ps2eelivereusetest
    add_executable(ps2eelivereusetest EXCLUDE_FROM_ALL tests/ee_live_reuse.cpp)
    target_link_libraries(ps2eelivereusetest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2eelivereusetest PRIVATE synchronization)
    endif()
    # A menu loaded again and again into one window, partly the same: a miss after a partial reuse translates only what is missing, and a
    # C switch next to changed data is served (issue #148), a made-up program and window, needs a C++ compiler: ninja ps2eelivereuse2test
    add_executable(ps2eelivereuse2test EXCLUDE_FROM_ALL tests/ee_live_reuse2.cpp)
    target_link_libraries(ps2eelivereuse2test PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2eelivereuse2test PRIVATE synchronization)
    endif()
    # A loaded image whose quick library a run left without its optimised one gets it on a later start, from its marker or (an older
    # cache) from memory, a made-up program and loaded code, needs a C++ compiler: ninja ps2eeliveimagetest
    add_executable(ps2eeliveimagetest EXCLUDE_FROM_ALL tests/ee_live_image.cpp)
    target_link_libraries(ps2eeliveimagetest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2eeliveimagetest PRIVATE synchronization)
    endif()
    # A newer link of the same overlay at the same address does not run the old one's library: ninja ps2eeliverelinktest
    add_executable(ps2eeliverelinktest EXCLUDE_FROM_ALL tests/ee_live_relink.cpp)
    target_include_directories(ps2eeliverelinktest PRIVATE runtime/src)
    target_link_libraries(ps2eeliverelinktest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2eeliverelinktest PRIVATE synchronization)
    endif()
    # Replacing a flat loaded-code overlay at the same base address translates the new overlay as a whole again once the old one
    # is no longer in place, while misses in the same overlay stay focused: ninja ps2eeliveflattest
    add_executable(ps2eeliveflattest EXCLUDE_FROM_ALL tests/ee_live_flat.cpp)
    target_include_directories(ps2eeliveflattest PRIVATE runtime/src)
    target_link_libraries(ps2eeliveflattest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2eeliveflattest PRIVATE synchronization)
    endif()
    # Loaded code beside data that keeps changing is translated once more after the first change, not again and again (issue 343),
    # a made-up program and window, needs a C++ compiler on the PATH: ninja ps2eelivelooptest
    add_executable(ps2eelivelooptest EXCLUDE_FROM_ALL tests/ee_live_loop.cpp runtime/src/dispatch.cpp runtime/src/ee_live.cpp recomp/eerecomp_gen.cpp)
    target_include_directories(ps2eelivelooptest PRIVATE runtime/src recomp)
    target_compile_definitions(ps2eelivelooptest PRIVATE PS2_DISPATCH_FAULTS PS2_LIVE_FAULTS)
    target_link_libraries(ps2eelivelooptest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2eelivelooptest PRIVATE synchronization)
    endif()
    # The libraries earlier runs left are opened by several threads first (live_build.hpp, open_ahead): no file stays open, broken and missing
    # ones do no harm, no game needed: ninja ps2liveopenaheadtest
    add_executable(ps2liveopenaheadtest EXCLUDE_FROM_ALL tests/live_open_ahead.cpp)
    target_include_directories(ps2liveopenaheadtest PRIVATE runtime/src)
    target_link_libraries(ps2liveopenaheadtest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2liveopenaheadtest PRIVATE synchronization)
    endif()
    # Speculative discoveries stay in soft checks with local checks at function boundaries: ninja ps2eeliveweaktest
    add_executable(ps2eeliveweaktest EXCLUDE_FROM_ALL tests/ee_live_weak.cpp)
    target_include_directories(ps2eeliveweaktest PRIVATE runtime/src)
    target_link_libraries(ps2eeliveweaktest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2eeliveweaktest PRIVATE synchronization)
    endif()
endif()
# the IOP thread manager tested through a synthetic module, no game needed: ninja ps2thbasetest
if(NOT EMSCRIPTEN)
    add_executable(ps2thbasetest EXCLUDE_FROM_ALL tests/iop_thbase.cpp)
    target_include_directories(ps2thbasetest PRIVATE runtime/src)
    target_link_libraries(ps2thbasetest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2thbasetest PRIVATE synchronization)  # the GS queue's WaitOnAddress, which the wgpu line above adds only with wgpu
    endif()
    # small certain faults of the IOP kernel (waiting lists, timers, alarms, DMA ends), no game needed: ninja ps2iopthreadstest
    add_executable(ps2iopthreadstest EXCLUDE_FROM_ALL tests/iop_threads.cpp)
    target_include_directories(ps2iopthreadstest PRIVATE runtime/src)
    target_link_libraries(ps2iopthreadstest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2iopthreadstest PRIVATE synchronization)
    endif()
    # the order of the IOP's threads: new priorities, rotation, interrupts, no game needed: ninja ps2ioprioritytest
    add_executable(ps2ioprioritytest EXCLUDE_FROM_ALL tests/iop_priority.cpp)
    target_include_directories(ps2ioprioritytest PRIVATE runtime/src)
    target_link_libraries(ps2ioprioritytest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2ioprioritytest PRIVATE synchronization)
    endif()
    # the IOP's clock as a driver reads it: it moves inside a slice and never goes back, no game needed: ninja ps2iopclocktest
    add_executable(ps2iopclocktest EXCLUDE_FROM_ALL tests/iop_clock.cpp)
    target_include_directories(ps2iopclocktest PRIVATE runtime/src)
    target_link_libraries(ps2iopclocktest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2iopclocktest PRIVATE synchronization)
    endif()
    # iop::run_until_ee_interrupt() wakes an idle EE as soon as the IOP raises a new EE interrupt (issue #332): ninja ps2iopeewaketest
    add_executable(ps2iopeewaketest EXCLUDE_FROM_ALL tests/iop_ee_wake.cpp)
    target_include_directories(ps2iopeewaketest PRIVATE runtime/src)
    target_link_libraries(ps2iopeewaketest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2iopeewaketest PRIVATE synchronization)
    endif()
    # the IOP's current thread across switches, faults and save states, no game needed: ninja ps2iopcurrenttest
    add_executable(ps2iopcurrenttest EXCLUDE_FROM_ALL tests/iop_current.cpp)
    target_include_directories(ps2iopcurrenttest PRIVATE runtime/src)
    target_link_libraries(ps2iopcurrenttest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2iopcurrenttest PRIVATE synchronization)
    endif()
    # the kernel's second list of its threads after a reset, a loaded state and a step back, no game needed: ninja ps2iopthreadlisttest
    add_executable(ps2iopthreadlisttest EXCLUDE_FROM_ALL tests/iop_thread_list.cpp)
    target_include_directories(ps2iopthreadlisttest PRIVATE runtime/src)
    target_link_libraries(ps2iopthreadlisttest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2iopthreadlisttest PRIVATE synchronization)
    endif()
    # loadcore RegisterLibraryEntries duplicate-version refusal (KE_LIBRARY_FOUND), no game needed: ninja ps2ioploadcoretest
    add_executable(ps2ioploadcoretest EXCLUDE_FROM_ALL tests/iop_loadcore.cpp)
    target_include_directories(ps2ioploadcoretest PRIVATE runtime/src)
    target_link_libraries(ps2ioploadcoretest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2ioploadcoretest PRIVATE synchronization)
    endif()
    # the emulation thread's big stack (host/big_stack_thread.hpp), no game and no runtime needed: ninja ps2bigstacktest
    add_executable(ps2bigstacktest EXCLUDE_FROM_ALL tests/big_stack.cpp)
    target_link_libraries(ps2bigstacktest PRIVATE pthread)
    # the same with the system's default thread stack: it must crash with a stack overflow, which shows the test above can fail
    add_executable(ps2bigstacktest_small EXCLUDE_FROM_ALL tests/big_stack.cpp)
    target_compile_definitions(ps2bigstacktest_small PRIVATE PS2_SMALL_STACK)
    target_link_libraries(ps2bigstacktest_small PRIVATE pthread)
    # a thread that still works in the background when the run ends, no game and no runtime needed: ninja ps2exitbackgroundtest
    add_executable(ps2exitbackgroundtest EXCLUDE_FROM_ALL tests/exit_background.cpp)
    target_include_directories(ps2exitbackgroundtest PRIVATE runtime/include)
    target_link_libraries(ps2exitbackgroundtest PRIVATE pthread)
    # the memory card file and save state writes, no game needed: ninja ps2savetest
    add_executable(ps2savetest EXCLUDE_FROM_ALL tests/save_files.cpp)
    target_include_directories(ps2savetest PRIVATE runtime/src)
    target_link_libraries(ps2savetest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2savetest PRIVATE synchronization)
    endif()
    # saves while compilers start and other programs hold the new file, no game and no compiler needed: ninja ps2savelocktest
    add_executable(ps2savelocktest EXCLUDE_FROM_ALL tests/save_lock.cpp)
    target_include_directories(ps2savelocktest PRIVATE runtime/src)
    target_link_libraries(ps2savelocktest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2savelocktest PRIVATE synchronization)
    endif()
    # which graphics chips get the draw program without wgpu's run-time checks by default (no game, no graphics): ninja ps2trustedtest
    add_executable(ps2trustedtest EXCLUDE_FROM_ALL tests/trusted_shader.cpp)
    target_include_directories(ps2trustedtest PRIVATE runtime/src)
    # triangle texel read bounds (runtime/src/gs/gpu/texel_bounds.hpp) against random UV and STQ triangles sampled like gs.wgsl: ninja ps2triangletexeltest
    add_executable(ps2triangletexeltest EXCLUDE_FROM_ALL tests/triangle_texel_bounds.cpp)
    target_include_directories(ps2triangletexeltest PRIVATE runtime/src)
    # PCSX2 texture pack naming, DDS/BC/PNG decoders, and bounds (runtime/src/gs/gpu/pcsx2tex.*): ninja ps2pcsx2textest
    add_executable(ps2pcsx2textest EXCLUDE_FROM_ALL tests/pcsx2tex.cpp host/quickmenu.cpp)
    target_include_directories(ps2pcsx2textest PRIVATE runtime/src runtime/include host)
    target_link_libraries(ps2pcsx2textest PRIVATE ps2runtime)
    # free-list override arena allocation, coalescing, and eviction (runtime/src/gs/gpu/override_arena.hpp): ninja ps2overridearenatest
    add_executable(ps2overridearenatest EXCLUDE_FROM_ALL tests/override_arena.cpp)
    target_include_directories(ps2overridearenatest PRIVATE runtime/src runtime/include)
    # the mip levels a shape can read (runtime/src/gs/gpu/mip_span.hpp) against random and awkward shapes sampled like gs.wgsl: ninja ps2mipspantest
    add_executable(ps2mipspantest EXCLUDE_FROM_ALL tests/mip_span.cpp)
    target_include_directories(ps2mipspantest PRIVATE runtime/src runtime/include)
    # the home folder shown as ~ in logs and reports (runtime/include/ps2/hide_home.hpp), no game and no runtime: ninja ps2hidehometest
    add_executable(ps2hidehometest EXCLUDE_FROM_ALL tests/hide_home.cpp)
    target_include_directories(ps2hidehometest PRIVATE runtime/include)
    # the picture pace's hold (runtime/include/ps2/pace.hpp) with made-up games, no game and no runtime needed: ninja ps2pacetest
    add_executable(ps2pacetest EXCLUDE_FROM_ALL tests/pace.cpp)
    target_include_directories(ps2pacetest PRIVATE runtime/include)
    # when the game's busy threads go before other programs (runtime/include/ps2/busy_threads.hpp), made-up PCs: ninja ps2busythreadstest
    add_executable(ps2busythreadstest EXCLUDE_FROM_ALL tests/busy_threads.cpp)
    target_include_directories(ps2busythreadstest PRIVATE runtime/include)
    # the pace's second sign of a new picture, for games that copy into one shown buffer (FRAME at the shown base): ninja ps2pacecopytest
    add_executable(ps2pacecopytest EXCLUDE_FROM_ALL tests/pace_copy.cpp)
    target_include_directories(ps2pacecopytest PRIVATE runtime/include)
    # the lines of the picture each video mode shows (480p must not be cut like a TV picture): ninja ps2displaylinestest
    add_executable(ps2displaylinestest EXCLUDE_FROM_ALL tests/display_lines.cpp)
    target_include_directories(ps2displaylinestest PRIVATE runtime/src)
    target_link_libraries(ps2displaylinestest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2displaylinestest PRIVATE synchronization)
    endif()
endif()

set(PS2_WGPU_DIR "${CMAKE_SOURCE_DIR}/third_party/wgpu-native" CACHE PATH "wgpu-native release folder")
if(EMSCRIPTEN OR EXISTS "${PS2_WGPU_DIR}/lib/libwgpu_native.a")
    set(PS2_GS_WGSL "${CMAKE_BINARY_DIR}/gs_wgsl.cpp")
    add_custom_command(OUTPUT "${PS2_GS_WGSL}"
        COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_SOURCE_DIR}/runtime/src/gs/gpu/gs.wgsl -DOUT=${PS2_GS_WGSL} -DNAME=kGsShader -P ${CMAKE_SOURCE_DIR}/cmake/embed.cmake
        DEPENDS runtime/src/gs/gpu/gs.wgsl cmake/embed.cmake VERBATIM)
    set(PS2_BLIT_WGSL "${CMAKE_BINARY_DIR}/blit_wgsl.cpp")
    add_custom_command(OUTPUT "${PS2_BLIT_WGSL}"
        COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_SOURCE_DIR}/runtime/src/gs/gpu/blit.wgsl -DOUT=${PS2_BLIT_WGSL} -DNAME=kBlitShader -P ${CMAKE_SOURCE_DIR}/cmake/embed.cmake
        DEPENDS runtime/src/gs/gpu/blit.wgsl cmake/embed.cmake VERBATIM)
    # The experimental hardware drawing path (hwdraw*, hwcache*, hwstat*): off unless PS2_GPU_HW=1 is set. The browser build
    # compiles the three files as empty stubs and embeds none of its shaders.
    set(PS2_HW_SOURCES runtime/src/gs/gpu/hwdraw.cpp runtime/src/gs/gpu/hwstat.cpp runtime/src/gs/gpu/hwcache.cpp)
    if(NOT EMSCRIPTEN)
        set(PS2_HW_WGSL "${CMAKE_BINARY_DIR}/hw_wgsl.cpp")
        add_custom_command(OUTPUT "${PS2_HW_WGSL}"
            COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_SOURCE_DIR}/runtime/src/gs/gpu/hwdraw.wgsl -DOUT=${PS2_HW_WGSL} -DNAME=kHwShader -P ${CMAKE_SOURCE_DIR}/cmake/embed.cmake
            DEPENDS runtime/src/gs/gpu/hwdraw.wgsl cmake/embed.cmake VERBATIM)
        set(PS2_CACHE_WGSL "${CMAKE_BINARY_DIR}/cache_wgsl.cpp")
        add_custom_command(OUTPUT "${PS2_CACHE_WGSL}"
            COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_SOURCE_DIR}/runtime/src/gs/gpu/hwcache.wgsl -DOUT=${PS2_CACHE_WGSL} -DNAME=kCacheShader -P ${CMAKE_SOURCE_DIR}/cmake/embed.cmake
            DEPENDS runtime/src/gs/gpu/hwcache.wgsl cmake/embed.cmake VERBATIM)
        set(PS2_HW_SYNC_WGSL "${CMAKE_BINARY_DIR}/hw_sync_wgsl.cpp")
        add_custom_command(OUTPUT "${PS2_HW_SYNC_WGSL}"
            COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_SOURCE_DIR}/runtime/src/gs/gpu/hwdraw_sync.wgsl -DOUT=${PS2_HW_SYNC_WGSL} -DNAME=kHwSyncShader -P ${CMAKE_SOURCE_DIR}/cmake/embed.cmake
            DEPENDS runtime/src/gs/gpu/hwdraw_sync.wgsl cmake/embed.cmake VERBATIM)
        list(APPEND PS2_HW_SOURCES "${PS2_HW_WGSL}" "${PS2_HW_SYNC_WGSL}" "${PS2_CACHE_WGSL}")
    endif()
    if(NOT PS2_PREBUILT)
        target_sources(ps2runtime PRIVATE runtime/src/gs/gpu/gpu.cpp runtime/src/gs/gpu/gpu_loss.cpp runtime/src/gs/gpu/pcsx2tex.cpp runtime/src/gs/gpu/tiles.cpp runtime/src/gs/gpu/d3d11_probe.cpp "${PS2_GS_WGSL}" "${PS2_BLIT_WGSL}" ${PS2_HW_SOURCES})
    endif()
    target_compile_definitions(ps2runtime ${PS2_API} PS2_GPU)
    if(EMSCRIPTEN)
        target_compile_options(ps2runtime PUBLIC --use-port=emdawnwebgpu)
        target_link_options(ps2runtime PUBLIC --use-port=emdawnwebgpu)
    else()
        if(NOT PS2_PREBUILT)
            target_include_directories(ps2runtime PRIVATE "${PS2_WGPU_DIR}/include")
        endif()
        if(NOT APPLE)  # wgpu-native's way of ending the program goes through gpu_loss.cpp (Apple's linker has no --wrap)
            target_link_options(ps2runtime ${PS2_API} -Wl,--wrap=_Unwind_RaiseException)
        endif()
        if(WIN32)
            target_link_libraries(ps2runtime ${PS2_API} "${PS2_WGPU_DIR}/lib/libwgpu_native.a" ws2_32 userenv ntdll synchronization pthread m)
        else()
            target_link_libraries(ps2runtime ${PS2_API} "${PS2_WGPU_DIR}/lib/libwgpu_native.a" dl pthread m)
        endif()
        if(APPLE)
            target_link_libraries(ps2runtime ${PS2_API} "-framework Metal" "-framework QuartzCore" "-framework Foundation" "-framework CoreFoundation" "-framework IOKit" "-framework IOSurface" objc)
        endif()
    endif()
    # the GS's mipmapping in the software reference and the draw program, no game data (docs/mipmap.md): ninja ps2mipmaptest
    if(NOT EMSCRIPTEN)
        add_executable(ps2mipmaptest EXCLUDE_FROM_ALL tests/mipmap.cpp)
        target_include_directories(ps2mipmaptest PRIVATE runtime/src)
        target_link_libraries(ps2mipmaptest PRIVATE ps2runtime)
        # the smooth texture filter's two cuts in the software reference (--chip: and the draw program), no game data: ninja ps2bilinearcuttest
        add_executable(ps2bilinearcuttest EXCLUDE_FROM_ALL tests/bilinear_cut.cpp)
        target_include_directories(ps2bilinearcuttest PRIVATE runtime/src)
        target_link_libraries(ps2bilinearcuttest PRIVATE ps2runtime)
        # the names of dumped and replaced textures (PS2_TEX_DUMP, PS2_TEX_OVERRIDES), no game data: ninja ps2texnamestest
        add_executable(ps2texnamestest EXCLUDE_FROM_ALL tests/tex_names.cpp)
        target_include_directories(ps2texnamestest PRIVATE runtime/src)
        target_link_libraries(ps2texnamestest PRIVATE ps2runtime)
    endif()
endif()

# Differential test of the experimental card path (hwdraw.cpp) against the painter: ninja ps2hwalpha. Links the runtime (the draw path is the game's own).
if(NOT EMSCRIPTEN AND EXISTS "${PS2_WGPU_DIR}/lib/libwgpu_native.a")
    add_executable(ps2hwalpha EXCLUDE_FROM_ALL tests/hwalpha.cpp)
    target_include_directories(ps2hwalpha PRIVATE runtime/src "${PS2_WGPU_DIR}/include")
    target_link_libraries(ps2hwalpha PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2hwalpha PRIVATE synchronization)
    endif()
endif()

# Stand-alone measurements of what the card path asks of a graphics card: ninja ps2hwprobe. Uses wgpu only, not the runtime.
if(NOT EMSCRIPTEN AND EXISTS "${PS2_WGPU_DIR}/lib/libwgpu_native.a")
    add_executable(ps2hwprobe EXCLUDE_FROM_ALL tests/hwprobe.cpp)
    target_include_directories(ps2hwprobe PRIVATE "${PS2_WGPU_DIR}/include")
    if(WIN32)
        target_link_libraries(ps2hwprobe PRIVATE "${PS2_WGPU_DIR}/lib/libwgpu_native.a" ws2_32 userenv ntdll synchronization pthread m)
    else()
        target_link_libraries(ps2hwprobe PRIVATE "${PS2_WGPU_DIR}/lib/libwgpu_native.a" dl pthread m)
    endif()
    if(APPLE)
        target_link_libraries(ps2hwprobe PRIVATE "-framework Metal" "-framework QuartzCore" "-framework Foundation" "-framework CoreFoundation" "-framework IOKit" "-framework IOSurface" objc)
    endif()
    # the window's present pass (blit.wgsl) into a texture, every look and quick menu filter, also against another blit.wgsl: ninja ps2blitlookstest
    add_executable(ps2blitlookstest EXCLUDE_FROM_ALL tests/blit_looks.cpp)
    target_include_directories(ps2blitlookstest PRIVATE "${PS2_WGPU_DIR}/include")
    if(WIN32)
        target_link_libraries(ps2blitlookstest PRIVATE "${PS2_WGPU_DIR}/lib/libwgpu_native.a" ws2_32 userenv ntdll synchronization pthread m)
    else()
        target_link_libraries(ps2blitlookstest PRIVATE "${PS2_WGPU_DIR}/lib/libwgpu_native.a" dl pthread m)
    endif()
    if(APPLE)
        target_link_libraries(ps2blitlookstest PRIVATE "-framework Metal" "-framework QuartzCore" "-framework Foundation" "-framework CoreFoundation" "-framework IOKit" "-framework IOSurface" objc)
    endif()
endif()

if(NOT EMSCRIPTEN)
    add_executable(ps2sifcmdtest EXCLUDE_FROM_ALL tests/sif_cmd_intr.cpp)
    target_include_directories(ps2sifcmdtest PRIVATE runtime/src)
    target_link_libraries(ps2sifcmdtest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2sifcmdtest PRIVATE synchronization)  # the GS queue's WaitOnAddress, which the wgpu line above adds only with wgpu
    endif()
    add_executable(ps2gscopytest EXCLUDE_FROM_ALL tests/gs_local_copy.cpp)
    target_include_directories(ps2gscopytest PRIVATE runtime/src)
    target_link_libraries(ps2gscopytest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2gscopytest PRIVATE synchronization)
    endif()
    # the CLUT decode under TEX0.CPSM=PSMCT24 (the Hitz 2002 gray-silhouette fix, port of e3a5acc): an indexed draw whose
    # alpha test sees the palette's uploaded 0x7f alpha only when the decode keeps it, on the software renderer and on wgpu
    # alike (ninja ps2clutcpsmtest && ./ps2clutcpsmtest; red before the fix, green after)
    add_executable(ps2clutcpsmtest EXCLUDE_FROM_ALL tests/clut_cpsm.cpp)
    target_include_directories(ps2clutcpsmtest PRIVATE runtime/src)
    target_link_libraries(ps2clutcpsmtest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2clutcpsmtest PRIVATE synchronization)
    endif()
    # the four-lane VU0 macro helpers the recompiler calls against the one-lane ones, and the flag liveness that goes with
    # them (headers and the decoder only, no game needed): ninja ps2vu0inlinetest && ./ps2vu0inlinetest [rounds]
    add_executable(ps2vu0inlinetest EXCLUDE_FROM_ALL tests/vu0_inline.cpp recomp/r5900.cpp)
    target_include_directories(ps2vu0inlinetest PRIVATE runtime/include recomp)
    # VU control-flow, E-bit return, and ILW/branch-register timing regression fixture: ninja ps2vuregtest
    add_executable(ps2vuregtest EXCLUDE_FROM_ALL tests/test_vu_regression.cpp)
    target_include_directories(ps2vuregtest PRIVATE runtime/src)
    target_link_libraries(ps2vuregtest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2vuregtest PRIVATE synchronization)
    endif()
    # every F9 problem report has its picture, or info.txt says why not: a made-up renderer and the software one, no game needed: ninja ps2reportpicturetest
    add_executable(ps2reportpicturetest EXCLUDE_FROM_ALL tests/report_picture.cpp)
    target_include_directories(ps2reportpicturetest PRIVATE runtime/src recomp "${PS2_WGPU_DIR}/include")
    target_link_libraries(ps2reportpicturetest PRIVATE ps2runtime Threads::Threads)
    if(WIN32)
        target_link_libraries(ps2reportpicturetest PRIVATE synchronization)
    endif()
    # the GS message ring between two threads (wrap, full ring, held batches, sleeps and wake-ups), no game needed: ninja ps2queuestresstest
    add_executable(ps2queuestresstest EXCLUDE_FROM_ALL tests/gs_queue_stress.cpp)
    target_include_directories(ps2queuestresstest PRIVATE runtime/src)
    target_link_libraries(ps2queuestresstest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2queuestresstest PRIVATE synchronization)
    endif()
    # the late float clean-up of the compiled VU1 programs against the old one, on every bit pattern and with the processor's
    # "denormals are zero" bit set (ps2/vu_ops.hpp), no game needed: ninja ps2vucleanuptest
    add_executable(ps2vucleanuptest EXCLUDE_FROM_ALL tests/test_vu_cleanup.cpp)
    target_include_directories(ps2vucleanuptest PRIVATE runtime/include)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|amd64")
        target_compile_options(ps2vucleanuptest PRIVATE -msse4.1)
    endif()
    # the vector CLIP of the compiled VU1 programs against the scalar reference, every bit pattern against six limits plus random
    # cases (ps2/vu_ops.hpp), no game needed: ninja ps2vucliptest
    add_executable(ps2vucliptest EXCLUDE_FROM_ALL tests/test_vu_clip.cpp)
    target_include_directories(ps2vucliptest PRIVATE runtime/include)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|amd64")
        target_compile_options(ps2vucliptest PRIVATE -msse4.1)
    endif()
    # the VU float rounding (cut toward zero, issue #128): the compiled VU1 helpers inside VuDaz against the model fp::add/fp::mul
    # and against the fast interpreter's add_cut/mul_cut (ps2/vu_cut.hpp), no game needed: ninja ps2vuroundtest
    add_executable(ps2vuroundtest EXCLUDE_FROM_ALL tests/test_vu_round.cpp)
    target_include_directories(ps2vuroundtest PRIVATE runtime/include)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|amd64")
        target_compile_options(ps2vuroundtest PRIVATE -msse4.1)
    endif()
    # the PS2's float arithmetic: a slow reference model against the recorded hardware results, and ps2/fpu.hpp against the model,
    # no game needed: ninja ps2floatfuzz. tests/float_fuzz.py adds both interpreters and the generated code
    add_executable(ps2floatfuzz EXCLUDE_FROM_ALL tests/float_fuzz.cpp)
    target_include_directories(ps2floatfuzz PRIVATE runtime/include)
    find_package(Threads REQUIRED)
    target_link_libraries(ps2floatfuzz PRIVATE Threads::Threads)
    add_executable(ps2vuefutest EXCLUDE_FROM_ALL tests/test_vu_efu.cpp)
    target_include_directories(ps2vuefutest PRIVATE runtime/include)
    # the decode cache's blocks (runtime/src/gs/gpu/gpu.cpp, for_cells) against the drawing program's address tables, no game needed: ninja ps2decodecachetest
    add_executable(ps2decodecachetest EXCLUDE_FROM_ALL tests/decode_cache.cpp)
    target_link_libraries(ps2decodecachetest PRIVATE ps2runtime)
    # the triangle set-up of the drawing thread (vectors, runtime/src/gs/gpu/setup.hpp) against the scalar arithmetic, bit for bit,
    # no game needed: ninja ps2drawsetuptest
    add_executable(ps2drawsetuptest EXCLUDE_FROM_ALL tests/draw_setup.cpp)
    target_include_directories(ps2drawsetuptest PRIVATE runtime/include runtime/src)
    # triangle strips set up in one go (gpu::draw_strip) against one gpu::draw per triangle: records, batches, lists and GS state bit for
    # bit; gpu.cpp is compiled into the test, so no graphics chip and no game needed: ninja ps2drawstriptest
    if(EXISTS "${PS2_WGPU_DIR}/lib/libwgpu_native.a")
        add_executable(ps2drawstriptest EXCLUDE_FROM_ALL tests/draw_strip.cpp)
        target_include_directories(ps2drawstriptest PRIVATE runtime/include runtime/src "${PS2_WGPU_DIR}/include")
        target_link_libraries(ps2drawstriptest PRIVATE ps2runtime)
    endif()
    # the tile lists of a drawing batch (runtime/src/gs/gpu/tiles.cpp) against the way they were built before, word for word; also times
    # batches recorded from a game. No game needed: ninja ps2tilelisttest
    add_executable(ps2tilelisttest EXCLUDE_FROM_ALL tests/tile_lists.cpp)
    target_include_directories(ps2tilelisttest PRIVATE runtime/include runtime/src)
    target_link_libraries(ps2tilelisttest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2tilelisttest PRIVATE synchronization)
    endif()
    # the tile lists kept per strip of two rows (PS2_GPU_STRIPS) against the lists per tile, filtered by the shapes' boxes: ninja ps2striplisttest
    add_executable(ps2striplisttest EXCLUDE_FROM_ALL tests/strip_lists.cpp)
    target_include_directories(ps2striplisttest PRIVATE runtime/include runtime/src)
    target_link_libraries(ps2striplisttest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2striplisttest PRIVATE synchronization)
    endif()
    # damaged disc images, IOP modules and boot ELFs refused cleanly, no game needed: ninja ps2discinputtest
    add_executable(ps2discinputtest EXCLUDE_FROM_ALL tests/disc_input.cpp)
    target_include_directories(ps2discinputtest PRIVATE runtime/src recomp)
    target_link_libraries(ps2discinputtest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2discinputtest PRIVATE synchronization)
    endif()
    # bad guest pointers and sizes at the IOP's libraries and the SIF cut or refused, no game needed: ninja ps2iopboundstest
    add_executable(ps2iopboundstest EXCLUDE_FROM_ALL tests/iop_bounds.cpp)
    target_include_directories(ps2iopboundstest PRIVATE runtime/src)
    target_link_libraries(ps2iopboundstest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2iopboundstest PRIVATE synchronization)
    endif()
    # the IOP interpreter's decode table against the interpreter before it, and code that changes under it (no game needed): ninja ps2iopdecodetest
    add_executable(ps2iopdecodetest EXCLUDE_FROM_ALL tests/iop_decode.cpp)
    target_include_directories(ps2iopdecodetest PRIVATE runtime/src)
    target_link_libraries(ps2iopdecodetest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2iopdecodetest PRIVATE synchronization)
    endif()
    # code of the IOP that is written over after it ran, by every way into its memory, and long runs cut by slices (no game needed): ninja ps2iopwritestest
    add_executable(ps2iopwritestest EXCLUDE_FROM_ALL tests/iop_writes.cpp)
    target_include_directories(ps2iopwritestest PRIVATE runtime/src)
    target_link_libraries(ps2iopwritestest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2iopwritestest PRIVATE synchronization)
    endif()
    # modload #9 and cdvdman #44 (Tales of Destiny 2 / Director's Cut, no game needed): ninja ps2talestest
    add_executable(ps2talestest EXCLUDE_FROM_ALL tests/iop_tales.cpp)
    target_include_directories(ps2talestest PRIVATE runtime/src)
    target_link_libraries(ps2talestest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2talestest PRIVATE synchronization)
    endif()
    # modload's load memory, LoadModuleWithOption, StopModule and UnloadModule (Dirge of Cerberus, no game needed): ninja ps2iopmodloadtest
    add_executable(ps2iopmodloadtest EXCLUDE_FROM_ALL tests/iop_modload.cpp)
    target_include_directories(ps2iopmodloadtest PRIVATE runtime/src)
    target_link_libraries(ps2iopmodloadtest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2iopmodloadtest PRIVATE synchronization)
    endif()
    # the sound chip's mixer against what it was before it was made faster, sample for sample (tests/spu2_reference.hpp; no game needed): ninja ps2spu2sametest
    add_executable(ps2spu2sametest EXCLUDE_FROM_ALL tests/spu2_same.cpp)
    target_include_directories(ps2spu2sametest PRIVATE runtime/src runtime/include tests)
    # ADMA sound on core 0 and what a second sceSdInit does to it (issue 51, no game needed): ninja ps2spu2core0test
    add_executable(ps2spu2core0test EXCLUDE_FROM_ALL tests/spu2_core0.cpp)
    target_include_directories(ps2spu2core0test PRIVATE runtime/src)
    target_link_libraries(ps2spu2core0test PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2spu2core0test PRIVATE synchronization)
    endif()
    # the sound-chip mixer on 120 random set-ups, every output sample, envelope and the sound memory fingerprinted,
    # no game needed: ninja ps2spu2mixrandomtest
    add_executable(ps2spu2mixrandomtest EXCLUDE_FROM_ALL tests/spu2_mix_random.cpp)
    target_include_directories(ps2spu2mixrandomtest PRIVATE runtime/src)
    target_link_libraries(ps2spu2mixrandomtest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2spu2mixrandomtest PRIVATE synchronization)
    endif()
    # the sound lines of the F9 problem report, no game needed: ninja ps2spu2summarytest
    add_executable(ps2spu2summarytest EXCLUDE_FROM_ALL tests/spu2_summary.cpp)
    target_include_directories(ps2spu2summarytest PRIVATE runtime/src)
    target_link_libraries(ps2spu2summarytest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2spu2summarytest PRIVATE synchronization)
    endif()
    # Sample-reader progress and silent output after ADSR stops, no game needed.
    add_executable(ps2spustoppedtest EXCLUDE_FROM_ALL tests/spu2_stopped_voice.cpp)
    target_include_directories(ps2spustoppedtest PRIVATE runtime/src)
    target_link_libraries(ps2spustoppedtest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2spustoppedtest PRIVATE synchronization)
    endif()
    # a running thread whose priority is set goes behind its equals (issue #320, Rule of Rose, no game needed): ninja ps2threadprioritytest
    add_executable(ps2threadprioritytest EXCLUDE_FROM_ALL tests/thread_priority.cpp)
    target_include_directories(ps2threadprioritytest PRIVATE runtime/src)
    target_link_libraries(ps2threadprioritytest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2threadprioritytest PRIVATE synchronization)
    endif()
    # the ids CreateThread gives out: first freed, first used (issue #321, no game needed): ninja ps2threadidstest
    add_executable(ps2threadidstest EXCLUDE_FROM_ALL tests/thread_ids.cpp)
    target_include_directories(ps2threadidstest PRIVATE runtime/src)
    target_link_libraries(ps2threadidstest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2threadidstest PRIVATE synchronization)
    endif()
    # the thread lists of the F9 problem report, no game needed: ninja ps2threadreporttest
    add_executable(ps2threadreporttest EXCLUDE_FROM_ALL tests/thread_report.cpp)
    target_include_directories(ps2threadreporttest PRIVATE runtime/src)
    target_link_libraries(ps2threadreporttest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2threadreporttest PRIVATE synchronization)
    endif()
    # an EE sceSifSetDma whose transfer list or packet is in the scratchpad (issues 96 and 101, no game needed): ninja ps2sifsprtest
    add_executable(ps2sifsprtest EXCLUDE_FROM_ALL tests/sif_spr_dma.cpp)
    target_include_directories(ps2sifsprtest PRIVATE runtime/src)
    target_link_libraries(ps2sifsprtest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2sifsprtest PRIVATE synchronization)
    endif()
    # sceSifGetOtherData aligns EE source to 16 bytes and IOP destination to 4 bytes (issue #333, no game needed): ninja ps2sifotherdatatest
    add_executable(ps2sifotherdatatest EXCLUDE_FROM_ALL tests/sif_get_other_data.cpp)
    target_include_directories(ps2sifotherdatatest PRIVATE runtime/src)
    target_link_libraries(ps2sifotherdatatest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2sifotherdatatest PRIVATE synchronization)
    endif()
    # an IOP reset with no image (SifIopReset("", 0), Need for Speed) and the waits after it, no game needed: ninja ps2iopresettest
    add_executable(ps2iopresettest EXCLUDE_FROM_ALL tests/iop_reboot_empty.cpp)
    target_include_directories(ps2iopresettest PRIVATE runtime/src)
    target_link_libraries(ps2iopresettest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2iopresettest PRIVATE synchronization)
    endif()
    # the log lines that list an IOP reboot image's modules and boot list, from crafted images (no game needed): ninja ps2romdirtest
    add_executable(ps2romdirtest EXCLUDE_FROM_ALL tests/iop_romdir.cpp)
    target_include_directories(ps2romdirtest PRIVATE runtime/src)
    target_link_libraries(ps2romdirtest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2romdirtest PRIVATE synchronization)
    endif()
    # files read from crafted memory card images by the runtime's card file system reader, and the damage it refuses (no game needed):
    # ninja ps2cardfilestest
    add_executable(ps2cardfilestest EXCLUDE_FROM_ALL tests/card_files.cpp)
    target_include_directories(ps2cardfilestest PRIVATE runtime/src)
    target_link_libraries(ps2cardfilestest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2cardfilestest PRIVATE synchronization)
    endif()
    # netplay, player 2: the host's card in memory only, this player's files untouched, random card images (no game needed): ninja ps2borrowedcardtest
    add_executable(ps2borrowedcardtest EXCLUDE_FROM_ALL tests/borrowed_card.cpp)
    target_include_directories(ps2borrowedcardtest PRIVATE runtime/src)
    target_link_libraries(ps2borrowedcardtest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2borrowedcardtest PRIVATE synchronization)
    endif()
    # SMFLAG's SIFINIT, CMDINIT and BOOTEND while the IOP boots after a reset (public issue 61, no game needed): ninja ps2iopbootflagstest
    add_executable(ps2iopbootflagstest EXCLUDE_FROM_ALL tests/iop_boot_flags.cpp)
    target_include_directories(ps2iopbootflagstest PRIVATE runtime/src)
    target_link_libraries(ps2iopbootflagstest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2iopbootflagstest PRIVATE synchronization)
    endif()
    # a SIF command from the EE that no IOP module handles (public issue 70, Madagascar's 0x80000004), no game needed: ninja ps2sifunhandledtest
    add_executable(ps2sifunhandledtest EXCLUDE_FROM_ALL tests/sif_unhandled_cmd.cpp)
    target_include_directories(ps2sifunhandledtest PRIVATE runtime/src)
    target_link_libraries(ps2sifunhandledtest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2sifunhandledtest PRIVATE synchronization)
    endif()
    # an interrupt pending at EI (or MTC0 Status, or a system call's return) is taken at once (issue 100, GTA Vice City, no game needed): ninja ps2eipendingtest
    # the EE timers' gate, flag and ZRET rules (#141); no game needed: ninja ps2timergatetest && ./ps2timergatetest
    add_executable(ps2timergatetest EXCLUDE_FROM_ALL tests/timer_gate.cpp)
    target_include_directories(ps2timergatetest PRIVATE runtime/src)
    target_link_libraries(ps2timergatetest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2timergatetest PRIVATE synchronization)
    endif()
    # the runner gives translated code the console's rounding, in the program and in interrupt handlers, and takes it back for its own code (no game needed): ninja ps2guestfloatstest
    add_executable(ps2guestfloatstest EXCLUDE_FROM_ALL tests/guest_floats.cpp)
    target_include_directories(ps2guestfloatstest PRIVATE runtime/src)
    target_link_libraries(ps2guestfloatstest PRIVATE ps2runtime Threads::Threads)
    if(WIN32)
        target_link_libraries(ps2guestfloatstest PRIVATE synchronization)
    endif()
    # threads that wait by yielding are skipped without a trace (issue 296, Atelier Iris' film player, no game needed): ninja ps2yieldskiptest
    add_executable(ps2yieldskiptest EXCLUDE_FROM_ALL tests/yield_skip.cpp)
    target_include_directories(ps2yieldskiptest PRIVATE runtime/src)
    target_link_libraries(ps2yieldskiptest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2yieldskiptest PRIVATE synchronization)
    endif()
    # the waiting-loop skip on a timer's count reads every count on its own turn (Digital Devil Saga's disc stream, no game needed):
    # ninja ps2timerspintest && ./ps2timerspintest
    add_executable(ps2timerspintest EXCLUDE_FROM_ALL tests/timer_spin.cpp)
    target_include_directories(ps2timerspintest PRIVATE runtime/src)
    target_link_libraries(ps2timerspintest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2timerspintest PRIVATE synchronization)
    endif()
    add_executable(ps2vu0polltest EXCLUDE_FROM_ALL tests/vu0_poll.cpp)
    target_include_directories(ps2vu0polltest PRIVATE runtime/src)
    target_link_libraries(ps2vu0polltest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2vu0polltest PRIVATE synchronization)
    endif()
    add_executable(ps2getcop0test EXCLUDE_FROM_ALL tests/getcop0.cpp)
    target_link_libraries(ps2getcop0test PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2getcop0test PRIVATE synchronization)
    endif()
    add_executable(ps2eipendingtest EXCLUDE_FROM_ALL tests/ei_pending.cpp)
    target_include_directories(ps2eipendingtest PRIVATE runtime/src)
    target_link_libraries(ps2eipendingtest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2eipendingtest PRIVATE synchronization)
    endif()
    # the interrupt trace (PS2_TRACE_INTC): handler calls, a chain that stops, why a cause does not run, the report; no game needed: ninja ps2irqtracetest
    add_executable(ps2irqtracetest EXCLUDE_FROM_ALL tests/irq_trace.cpp)
    target_include_directories(ps2irqtracetest PRIVATE runtime/src)
    target_link_libraries(ps2irqtracetest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2irqtracetest PRIVATE synchronization)
    endif()
    # a game routine that never returns (handler, callback) is named at the end of the run and in the F9 report; no game needed: ninja ps2stuckroutinetest
    add_executable(ps2stuckroutinetest EXCLUDE_FROM_ALL tests/stuck_routine.cpp)
    target_include_directories(ps2stuckroutinetest PRIVATE runtime/src)
    target_link_libraries(ps2stuckroutinetest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2stuckroutinetest PRIVATE synchronization)
    endif()
    # a system call the game installs itself runs its handler from memory when the build has no translation of it; no game needed: ninja ps2ownsyscalltest
    add_executable(ps2ownsyscalltest EXCLUDE_FROM_ALL tests/own_syscall.cpp)
    target_include_directories(ps2ownsyscalltest PRIVATE runtime/src)
    target_link_libraries(ps2ownsyscalltest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2ownsyscalltest PRIVATE synchronization)
    endif()
    # PS2_WATCH_REGS=2 names what moves in each turn of a loop that keeps writing into the watched range; no game needed: ninja ps2watchlooptest
    add_executable(ps2watchlooptest EXCLUDE_FROM_ALL tests/watch_loop.cpp)
    target_include_directories(ps2watchlooptest PRIVATE runtime/src)
    target_link_libraries(ps2watchlooptest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2watchlooptest PRIVATE synchronization)
    endif()
    # PS2_WATCH_REGS=3 with PS2_INTERP_RANGE=all prints the branches, loads and hardware reads of two turns of a loop (switch read once per process, so its own program); no game needed: ninja ps2watchloop3test
    add_executable(ps2watchloop3test EXCLUDE_FROM_ALL tests/watch_loop3.cpp)
    target_include_directories(ps2watchloop3test PRIVATE runtime/src)
    target_link_libraries(ps2watchloop3test PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2watchloop3test PRIVATE synchronization)
    endif()
    # the IPU's inverse transform (BDEC) gives the same pixels bit for bit as the one it replaced, on millions of random blocks (no game needed): ninja ps2idctexacttest
    add_executable(ps2idctexacttest EXCLUDE_FROM_ALL tests/idct_exact.cpp)
    target_include_directories(ps2idctexacttest PRIVATE runtime/src)
    target_link_libraries(ps2idctexacttest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2idctexacttest PRIVATE synchronization)
    endif()
    # the whole film decoder answers and puts out what it did before it was made faster: random commands (IDEC, BDEC, PACK, broken codes, too little input) over a made-up film (no game needed): ninja ps2ipurandomtest
    add_executable(ps2ipurandomtest EXCLUDE_FROM_ALL tests/ipu_random.cpp)
    target_include_directories(ps2ipurandomtest PRIVATE runtime/src)
    target_link_libraries(ps2ipurandomtest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2ipurandomtest PRIVATE synchronization)
    endif()
    # a fromIPU transfer started behind the command ends after its bus time, not inside its start, so an interrupt the program enables right behind it is not lost, and a GIF chain under D_CTRL stall control waits at D_STADR for it (#146, Harry Potter and the Prisoner of Azkaban, no game needed): ninja ps2ipuoutendtest
    add_executable(ps2ipuoutendtest EXCLUDE_FROM_ALL tests/ipu_out_end.cpp)
    target_include_directories(ps2ipuoutendtest PRIVATE runtime/src)
    target_link_libraries(ps2ipuoutendtest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2ipuoutendtest PRIVATE synchronization)
    endif()
    # the end of such a transfer is seen at its time by a program that waits for it in a loop, not at the end of the running slice; the program is a small one of the test's own, in real slices (Devil May Cry's castle gate, no game needed): ninja ps2ipuoutslicetest
    add_executable(ps2ipuoutslicetest EXCLUDE_FROM_ALL tests/ipu_out_slice.cpp)
    target_include_directories(ps2ipuoutslicetest PRIVATE runtime/src)
    target_link_libraries(ps2ipuoutslicetest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2ipuoutslicetest PRIVATE synchronization)
    endif()
    # BDEC saturates an intra macroblock to 0..255 and leaves a non-intra one signed (no game needed): ninja ps2ipubdecintratest
    add_executable(ps2ipubdecintratest EXCLUDE_FROM_ALL tests/ipu_bdec_intra.cpp)
    target_include_directories(ps2ipubdecintratest PRIVATE runtime/src)
    target_link_libraries(ps2ipubdecintratest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2ipubdecintratest PRIVATE synchronization)
    endif()
    # a core's mix is saturated to 16 bits before its master volume (no game needed): ninja ps2spu2mixsaturatetest
    add_executable(ps2spu2mixsaturatetest EXCLUDE_FROM_ALL tests/spu2_mix_saturate.cpp)
    target_include_directories(ps2spu2mixsaturatetest PRIVATE runtime/src)
    target_link_libraries(ps2spu2mixsaturatetest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2spu2mixsaturatetest PRIVATE synchronization)
    endif()
    # the envelope of a voice just keyed on, as a sound driver reads it two samples later (issue #283, no game needed): ninja ps2spu2envxtest
    add_executable(ps2spu2envxtest EXCLUDE_FROM_ALL tests/spu2_envx_key_on.cpp)
    target_include_directories(ps2spu2envxtest PRIVATE runtime/src)
    target_link_libraries(ps2spu2envxtest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2spu2envxtest PRIVATE synchronization)
    endif()
    # a write that stops a running DMA channel clears only STR, so libmpeg's suspend and restart of a toIPU chain keeps it a chain (Baldur's Gate: Dark Alliance, Suikoden IV, no game needed): ninja ps2dmachcrstoptest
    add_executable(ps2iosubwordw1ctest EXCLUDE_FROM_ALL tests/io_subword_w1c.cpp)
    target_include_directories(ps2iosubwordw1ctest PRIVATE runtime/src)
    target_link_libraries(ps2iosubwordw1ctest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2iosubwordw1ctest PRIVATE synchronization)
    endif()
    add_executable(ps2dmachcrstoptest EXCLUDE_FROM_ALL tests/dma_chcr_stop.cpp)
    target_include_directories(ps2dmachcrstoptest PRIVATE runtime/src)
    target_link_libraries(ps2dmachcrstoptest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2dmachcrstoptest PRIVATE synchronization)
    endif()
    # a sound stream sent by auto-DMA moves the IOP DMA channel's address on as the chip takes it in (issue 100, GTA Vice City, no game needed): ninja ps2admaprogresstest
    add_executable(ps2admaprogresstest EXCLUDE_FROM_ALL tests/adma_progress.cpp)
    target_include_directories(ps2admaprogresstest PRIVATE runtime/src)
    target_link_libraries(ps2admaprogresstest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2admaprogresstest PRIVATE synchronization)
    endif()
    # an IOP sceSifSetDma with SIF_DMA_INT_O raises the EE's SIF0 interrupt, channel 5 (public report 71, no game needed): ninja ps2sifdmatest
    add_executable(ps2sifdmatest EXCLUDE_FROM_ALL tests/sif_dma_intr.cpp)
    target_include_directories(ps2sifdmatest PRIVATE runtime/src)
    target_link_libraries(ps2sifdmatest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2sifdmatest PRIVATE synchronization)
    endif()
    # a read through an uncached mirror of main memory sees what the IOP wrote by then, two SIF transfers in their order (no game needed):
    # ninja ps2uncachedreadtest
    add_executable(ps2uncachedreadtest EXCLUDE_FROM_ALL tests/uncached_read_iop.cpp)
    target_include_directories(ps2uncachedreadtest PRIVATE runtime/src)
    target_link_libraries(ps2uncachedreadtest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2uncachedreadtest PRIVATE synchronization)
    endif()
    # the SIF log names the server of an EE call and the run's summary counts the calls per server (public report 71, no game needed): ninja ps2sifcalllogtest
    add_executable(ps2sifcalllogtest EXCLUDE_FROM_ALL tests/sif_call_log.cpp)
    target_include_directories(ps2sifcalllogtest PRIVATE runtime/src)
    target_link_libraries(ps2sifcalllogtest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2sifcalllogtest PRIVATE synchronization)
    endif()
    # cdvdman's sceCdSC (#50) and sceCdRC (#51) answer like a drive with a disc (issue 57, no game needed): ninja ps2cdvdsctest
    add_executable(ps2cdvdsctest EXCLUDE_FROM_ALL tests/cdvd_sc_rc.cpp)
    target_include_directories(ps2cdvdsctest PRIVATE runtime/src)
    target_link_libraries(ps2cdvdsctest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2cdvdsctest PRIVATE synchronization)
    endif()
    # PS2_CD_SEEK_MS makes an IOP module's disc read that starts somewhere else take longer (issue 258, no game needed): ninja ps2cdvdseektest
    add_executable(ps2cdvdseektest EXCLUDE_FROM_ALL tests/cdvd_seek.cpp)
    target_include_directories(ps2cdvdseektest PRIVATE runtime/src)
    target_link_libraries(ps2cdvdseektest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2cdvdseektest PRIVATE synchronization)
    endif()
    # cdvdman's sceCdSeek (#7) ends with sceCdCallback(4) and sceCdDiskReady (#13) says not ready while a command runs (issues 276 and 277, no game needed): ninja ps2cdvdreadytest
    add_executable(ps2cdvdreadytest EXCLUDE_FROM_ALL tests/cdvd_ready.cpp)
    target_include_directories(ps2cdvdreadytest PRIVATE runtime/src)
    target_link_libraries(ps2cdvdreadytest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2cdvdreadytest PRIVATE synchronization)
    endif()
    # the EE's sceCdBreak and sceCdGetError (issue #313, no game needed): ninja ps2cdvdbreaktest
    add_executable(ps2cdvdbreaktest EXCLUDE_FROM_ALL tests/cdvd_break_ee.cpp)
    target_include_directories(ps2cdvdbreaktest PRIVATE runtime/src)
    target_link_libraries(ps2cdvdbreaktest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2cdvdbreaktest PRIVATE synchronization)
    endif()
    # the EE's sceCdInit waits for the drive's running command (no game needed): ninja ps2cdvdinittest
    add_executable(ps2cdvdinittest EXCLUDE_FROM_ALL tests/cdvd_init_ee.cpp)
    target_include_directories(ps2cdvdinittest PRIVATE runtime/src)
    target_link_libraries(ps2cdvdinittest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2cdvdinittest PRIVATE synchronization)
    endif()
    # cdvdman's sceCdStandby, sceCdStop, sceCdPause and sceCdBreak (#5, #15, #38, #39) end with their callback (no game needed): ninja ps2cdvdcommandstest
    add_executable(ps2cdvdcommandstest EXCLUDE_FROM_ALL tests/cdvd_commands.cpp)
    target_include_directories(ps2cdvdcommandstest PRIVATE runtime/src)
    target_link_libraries(ps2cdvdcommandstest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2cdvdcommandstest PRIVATE synchronization)
    endif()
    # the OHCI controller and the virtual SingStar USB converter, no game needed: ninja ps2usbsingstartest
    add_executable(ps2usbsingstartest EXCLUDE_FROM_ALL tests/usb_singstar.cpp)
    target_include_directories(ps2usbsingstartest PRIVATE runtime/src)
    target_link_libraries(ps2usbsingstartest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2usbsingstartest PRIVATE synchronization)
    endif()
    # a two-layer disc's plain search reads layer 0, cdvdman sceCdRM (#64), the i.LINK link chip with no cable (issues 57 and 91, no game needed): ninja ps2disclayerstest
    add_executable(ps2disclayerstest EXCLUDE_FROM_ALL tests/disc_layers_ilink.cpp)
    target_include_directories(ps2disclayerstest PRIVATE runtime/src)
    target_link_libraries(ps2disclayerstest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2disclayerstest PRIVATE synchronization)
    endif()
    # the EE's FILEIO calls in the old and the newer packet layout, rom0:ROMVER (issue 78, no game needed): ninja ps2fileiolayoutstest
    add_executable(ps2fileiolayoutstest EXCLUDE_FROM_ALL tests/fileio_layouts.cpp)
    target_include_directories(ps2fileiolayoutstest PRIVATE runtime/src)
    target_link_libraries(ps2fileiolayoutstest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2fileiolayoutstest PRIVATE synchronization)
    endif()
    # dopen, dread and dclose on the disc from the EE (both packet layouts) and from an IOP module (no game needed): ninja ps2discfoldertest
    add_executable(ps2discfoldertest EXCLUDE_FROM_ALL tests/disc_folder.cpp)
    target_include_directories(ps2discfoldertest PRIVATE runtime/src)
    target_link_libraries(ps2discfoldertest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2discfoldertest PRIVATE synchronization)
    endif()
    # LOADFILE call 1 (sceSifLoadElf) copies an EE program from the disc into the EE's memory (issue 98, no game needed): ninja ps2loadfileelftest
    add_executable(ps2loadfileelftest EXCLUDE_FROM_ALL tests/loadfile_elf.cpp)
    target_include_directories(ps2loadfileelftest PRIVATE runtime/src)
    target_link_libraries(ps2loadfileelftest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2loadfileelftest PRIVATE synchronization)
    endif()
    # the stream command sceCdStStat answers the sectors in the stream buffer (issue 44, no game needed): ninja ps2cdvdstreamstattest
    add_executable(ps2cdvdstreamstattest EXCLUDE_FROM_ALL tests/cdvd_stream_stat.cpp)
    target_include_directories(ps2cdvdstreamstattest PRIVATE runtime/src)
    target_link_libraries(ps2cdvdstreamstattest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2cdvdstreamstattest PRIVATE synchronization)
    endif()
    # two RPC calls on one EE client before the first ended: each end wakes its own caller (issue 106, no game needed): ninja ps2sifcalloverlaptest
    add_executable(ps2sifcalloverlaptest EXCLUDE_FROM_ALL tests/sif_call_overlap.cpp)
    target_include_directories(ps2sifcalloverlaptest PRIVATE runtime/src)
    target_link_libraries(ps2sifcalloverlaptest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2sifcalloverlaptest PRIVATE synchronization)
    endif()
    # calls to cdvdfsv's N server while a read is held wait their turn and all get their end, also over a saved state (issue #283, no game needed): ninja ps2sifheldtest
    add_executable(ps2sifheldtest EXCLUDE_FROM_ALL tests/sif_held_calls.cpp)
    target_include_directories(ps2sifheldtest PRIVATE runtime/src)
    target_link_libraries(ps2sifheldtest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2sifheldtest PRIVATE synchronization)
    endif()
    # the stop log names what a hanging IOP sound driver waits for (private issue 56, no game needed): ninja ps2iopwaitlogtest
    add_executable(ps2iopwaitlogtest EXCLUDE_FROM_ALL tests/iop_wait_log.cpp)
    target_include_directories(ps2iopwaitlogtest PRIVATE runtime/src)
    target_link_libraries(ps2iopwaitlogtest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2iopwaitlogtest PRIVATE synchronization)
    endif()
    # the log names the thread, its registers and its stack when IOP code runs into rubbish: ninja ps2iopcrashlogtest
    add_executable(ps2iopcrashlogtest EXCLUDE_FROM_ALL tests/iop_crash_log.cpp)
    target_include_directories(ps2iopcrashlogtest PRIVATE runtime/src)
    target_link_libraries(ps2iopcrashlogtest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2iopcrashlogtest PRIVATE synchronization)
    endif()
    # a bind to an RPC server nobody registered waits once, later binds to it are answered within a frame (Mercenaries, no game needed): ninja ps2sifbindtest
    add_executable(ps2sifbindtest EXCLUDE_FROM_ALL tests/sif_bind_wait.cpp)
    target_include_directories(ps2sifbindtest PRIVATE runtime/src)
    target_link_libraries(ps2sifbindtest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2sifbindtest PRIVATE synchronization)
    endif()
    # an IOP call to an EE server registered without a receive buffer is delivered, its data at EE address 0 (issue 256, no game needed): ninja ps2sifcallnobuftest
    add_executable(ps2sifcallnobuftest EXCLUDE_FROM_ALL tests/sif_call_nobuf.cpp)
    target_include_directories(ps2sifcallnobuftest PRIVATE runtime/src)
    target_link_libraries(ps2sifcallnobuftest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2sifcallnobuftest PRIVATE synchronization)
    endif()
    # the EE's sceCdReadChain reads a whole list of places on the disc in one call (no game needed): ninja ps2cdvdchaintest
    add_executable(ps2cdvdchaintest EXCLUDE_FROM_ALL tests/cdvd_chain.cpp)
    target_include_directories(ps2cdvdchaintest PRIVATE runtime/src)
    target_link_libraries(ps2cdvdchaintest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2cdvdchaintest PRIVATE synchronization)
    endif()
    # devctl on cdrom0: from an IOP module and from the EE (no game needed): ninja ps2cdvddevctltest
    add_executable(ps2cdvddevctltest EXCLUDE_FROM_ALL tests/cdvd_devctl.cpp)
    target_include_directories(ps2cdvddevctltest PRIVATE runtime/src)
    target_link_libraries(ps2cdvddevctltest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2cdvddevctltest PRIVATE synchronization)
    endif()
    # ioman AddDrv and DelDrv call the driver's init and deinit and keep a table of its devices (no game needed): ninja ps2iomandrvtest
    add_executable(ps2iomandrvtest EXCLUDE_FROM_ALL tests/ioman_drivers.cpp)
    target_include_directories(ps2iomandrvtest PRIVATE runtime/src)
    target_link_libraries(ps2iomandrvtest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2iomandrvtest PRIVATE synchronization)
    endif()
    # an UNPACK with CL 0 (or before any STCYCL) takes its data and the stream stays in step, no game needed: ninja ps2viftest
    add_executable(ps2viftest EXCLUDE_FROM_ALL tests/vif_cycle.cpp)
    target_include_directories(ps2viftest PRIVATE runtime/src)
    target_link_libraries(ps2viftest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2viftest PRIVATE synchronization)
    endif()
    # the test switch PS2_CD_SEEK_MS also holds for the EE's disc reads (cdvdfsv, issue 283, no game needed): ninja ps2cdvdeeseektest, run it and `ps2cdvdeeseektest off`
    add_executable(ps2cdvdeeseektest EXCLUDE_FROM_ALL tests/cdvd_ee_seek.cpp)
    target_include_directories(ps2cdvdeeseektest PRIVATE runtime/src)
    target_link_libraries(ps2cdvdeeseektest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2cdvdeeseektest PRIVATE synchronization)
    endif()
    # PS2_EE_SPEED from 50: slices, clock and the one-cycle floor (issue 276, no game needed): ninja ps2eespeedtest, run it as `ps2eespeedtest 50` and with other values
    add_executable(ps2eespeedtest EXCLUDE_FROM_ALL tests/ee_speed.cpp)
    target_include_directories(ps2eespeedtest PRIVATE runtime/src)
    target_link_libraries(ps2eespeedtest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2eespeedtest PRIVATE synchronization)
    endif()
    # VIF1 reads other data as commands: programs that never end no longer stop the game for minutes (no game needed): ninja ps2viflosttest
    add_executable(ps2viflosttest EXCLUDE_FROM_ALL tests/vif_lost.cpp)
    target_include_directories(ps2viflosttest PRIVATE runtime/src)
    target_link_libraries(ps2viflosttest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2viflosttest PRIVATE synchronization)
    endif()
    # the same with compiled programs, and a chain of compiled programs that jump to each other ends (no game needed): ninja ps2viflostcompiledtest
    add_executable(ps2viflostcompiledtest EXCLUDE_FROM_ALL tests/vif_lost_compiled.cpp)
    target_include_directories(ps2viflostcompiledtest PRIVATE runtime/src)
    target_link_libraries(ps2viflostcompiledtest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2viflostcompiledtest PRIVATE synchronization)
    endif()
    # VIF1 GS-to-RAM DMA completes separately from a pending upload (TimeSplitters 2, no game needed): ninja ps2vifreadbacktest
    add_executable(ps2vifreadbacktest EXCLUDE_FROM_ALL tests/vif_readback_dma.cpp)
    target_include_directories(ps2vifreadbacktest PRIVATE runtime/src)
    target_link_libraries(ps2vifreadbacktest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2vifreadbacktest PRIVATE synchronization)
    endif()
    # SIGNAL, FINISH and LABEL in a VU1 XGKICK packet reach CSR and the EE at the same time with the vector thread on or off: ninja ps2path1signaltest
    add_executable(ps2path1signaltest EXCLUDE_FROM_ALL tests/path1_signal.cpp)
    target_include_directories(ps2path1signaltest PRIVATE runtime/src)
    target_link_libraries(ps2path1signaltest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2path1signaltest PRIVATE synchronization)
    endif()
    # Picture tiles that all go to one place by PATH3 wait for the quad that draws them (Gradius V, pull request #341), no game needed:
    # ninja ps2path3queuetest, then ps2path3queuetest [cpu|classic|d3d11|d3d12|vulkan] [threads] [off|listed|cost]
    add_executable(ps2path3queuetest EXCLUDE_FROM_ALL tests/path3_queue.cpp)
    target_include_directories(ps2path3queuetest PRIVATE runtime/src)
    target_link_libraries(ps2path3queuetest PRIVATE ps2runtime)
    if(PS2_GS_PCSX2)
        target_compile_definitions(ps2path3queuetest PRIVATE WITH_PCSX2_GS)
        ps2_link_pcsx2_gs(ps2path3queuetest)
    elseif(WIN32)
        target_link_libraries(ps2path3queuetest PRIVATE synchronization)
    endif()
    # PS2_TIME's wait for the drawing (gs::flush_and_wait) waits for the drawing thread instead of doing its work: ninja ps2timewaittest
    add_executable(ps2timewaittest EXCLUDE_FROM_ALL tests/time_wait_drawing.cpp)
    target_include_directories(ps2timewaittest PRIVATE runtime/src)
    target_link_libraries(ps2timewaittest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2timewaittest PRIVATE synchronization)
    endif()
    # the depth round trip (issue #122) sent back through VIF1 and GIF chains while VU1 kicks, in every thread mode:
    # ninja ps2depthtriptest, then PS2_DEPTH_TRIP=1 ps2depthtriptest vif (without "vif" it prints the lines tests/depth_trip.py compares)
    add_executable(ps2depthtriptest EXCLUDE_FROM_ALL tests/depth_trip.cpp)
    target_include_directories(ps2depthtriptest PRIVATE runtime/src)
    target_link_libraries(ps2depthtriptest PRIVATE ps2runtime)
    if(PS2_GS_PCSX2)  # PS2_GS=pcsx2 runs it through PCSX2's renderer: python tests/depth_trip.py --exe <it> --gs d3d11
        ps2_link_pcsx2_gs(ps2depthtriptest)
        target_compile_definitions(ps2depthtriptest PRIVATE DEPTH_TRIP_PCSX2)
    endif()
    if(WIN32)
        target_link_libraries(ps2depthtriptest PRIVATE synchronization)
    endif()
    # PCSX2's renderer behind our GIF and GS registers: ninja ps2pcsx2wiretest, then ps2pcsx2wiretest d3d11 [threads]
    if(PS2_GS_PCSX2)
        add_executable(ps2pcsx2wiretest EXCLUDE_FROM_ALL tests/pcsx2_wire.cpp)
        target_link_libraries(ps2pcsx2wiretest PRIVATE ps2runtime)
        ps2_link_pcsx2_gs(ps2pcsx2wiretest)
        # it loses the graphics device, the classic renderer goes on: ninja ps2pcsx2losstest, then ps2pcsx2losstest list d3d12
        add_executable(ps2pcsx2losstest EXCLUDE_FROM_ALL tests/pcsx2_loss.cpp)
        target_link_libraries(ps2pcsx2losstest PRIVATE ps2runtime)
        ps2_link_pcsx2_gs(ps2pcsx2losstest)
        # the other way round, the classic renderer loses it: ninja ps2classiclosstest, then ps2classiclosstest held removed dx12 threads
        add_executable(ps2classiclosstest EXCLUDE_FROM_ALL tests/classic_loss.cpp)
        target_link_libraries(ps2classiclosstest PRIVATE ps2runtime)
        ps2_link_pcsx2_gs(ps2classiclosstest)
        # a renderer does not get the window: ninja ps2rendererwindowtest, then ps2rendererwindowtest held d3d12 dx12 threads
        if(WIN32)
            add_executable(ps2rendererwindowtest EXCLUDE_FROM_ALL tests/renderer_window.cpp)
            target_link_libraries(ps2rendererwindowtest PRIVATE ps2runtime)
            ps2_link_pcsx2_gs(ps2rendererwindowtest)
        endif()
        # a film without a window must not fill the memory: ninja ps2pcsx2memorytest, then ps2pcsx2memorytest d3d11|d3d12|vulkan
        add_executable(ps2pcsx2memorytest EXCLUDE_FROM_ALL tests/pcsx2_memory.cpp)
        target_link_libraries(ps2pcsx2memorytest PRIVATE ps2runtime)
        ps2_link_pcsx2_gs(ps2pcsx2memorytest)
        # packets that come in pieces: ninja ps2pcsx2cuttest, then ps2pcsx2cuttest [d3d11|d3d12|vulkan]
        add_executable(ps2pcsx2cuttest EXCLUDE_FROM_ALL tests/pcsx2_cut.cpp)
        target_link_libraries(ps2pcsx2cuttest PRIVATE ps2runtime)
        ps2_link_pcsx2_gs(ps2pcsx2cuttest)
        # the quick menu over its picture, the live resolution: ninja ps2pcsx2menutest, then ps2pcsx2menutest d3d11|d3d12|vulkan
        # (Linux: vulkan only, with a hidden SDL window: SDL_VIDEODRIVER=x11 or wayland)
        if(NOT WIN32 AND NOT APPLE)
            find_package(SDL2 QUIET)
        endif()
        if(WIN32 OR (TARGET SDL2::SDL2 AND NOT APPLE))
            add_executable(ps2pcsx2menutest EXCLUDE_FROM_ALL tests/pcsx2_menu.cpp tests/present_capture_vulkan.cpp)
            if(WIN32)
                target_sources(ps2pcsx2menutest PRIVATE tests/present_capture.cpp)
            else()
                target_link_libraries(ps2pcsx2menutest PRIVATE SDL2::SDL2)
            endif()
            target_include_directories(ps2pcsx2menutest PRIVATE runtime/src)
            set_source_files_properties(tests/present_capture_vulkan.cpp PROPERTIES COMPILE_OPTIONS "$<TARGET_PROPERTY:ps2pcsx2gs_flags,INTERFACE_COMPILE_OPTIONS>;-msse4.1;-mfxsr"
                INCLUDE_DIRECTORIES "$<TARGET_PROPERTY:ps2pcsx2gs_flags,INTERFACE_INCLUDE_DIRECTORIES>" COMPILE_DEFINITIONS "$<TARGET_PROPERTY:ps2pcsx2gs_flags,INTERFACE_COMPILE_DEFINITIONS>")
            target_link_libraries(ps2pcsx2menutest PRIVATE ps2runtime)
            ps2_link_pcsx2_gs(ps2pcsx2menutest)
            # the picture looks and the overscan crop at its last step: ninja ps2pcsx2looktest, then ps2pcsx2looktest d3d11|d3d12|vulkan
            add_executable(ps2pcsx2looktest EXCLUDE_FROM_ALL tests/pcsx2_look.cpp tests/present_capture_vulkan.cpp)
            if(WIN32)
                target_sources(ps2pcsx2looktest PRIVATE tests/present_capture.cpp)
            else()
                target_link_libraries(ps2pcsx2looktest PRIVATE SDL2::SDL2)
            endif()
            target_include_directories(ps2pcsx2looktest PRIVATE runtime/src)
            target_link_libraries(ps2pcsx2looktest PRIVATE ps2runtime)
            ps2_link_pcsx2_gs(ps2pcsx2looktest)
        endif()
    endif()
    # when the VIF1 and GIF channel ends come in Airblade's start-up sequence (issue #110), and a program acknowledge that eats a pending end: ninja ps2airbladedmatest
    add_executable(ps2airbladedmatest EXCLUDE_FROM_ALL tests/airblade_dma_order.cpp)
    target_include_directories(ps2airbladedmatest PRIVATE runtime/src)
    target_link_libraries(ps2airbladedmatest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2airbladedmatest PRIVATE synchronization)
    endif()
    # every UNPACK form under every STMOD, mask and write cycle equals the lane-by-lane rules, no game needed: ninja ps2vifunpacktest
    add_executable(ps2vifunpacktest EXCLUDE_FROM_ALL tests/vif_unpack_modes.cpp)
    target_include_directories(ps2vifunpacktest PRIVATE runtime/src)
    target_link_libraries(ps2vifunpacktest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2vifunpacktest PRIVATE synchronization)
    endif()
    # random VIF1 lists a word at a time, as DMA chains cut anywhere, and with the vector thread on do the same, no game needed: ninja ps2vifstreamtest
    add_executable(ps2vifstreamtest EXCLUDE_FROM_ALL tests/vif_stream.cpp)
    target_include_directories(ps2vifstreamtest PRIVATE runtime/src)
    target_link_libraries(ps2vifstreamtest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2vifstreamtest PRIVATE synchronization)
    endif()
    # an XGKICK packet without an end does not swallow the next kick's packet (public issue 69), no game needed: ninja ps2gifrunawaytest
    add_executable(ps2gifrunawaytest EXCLUDE_FROM_ALL tests/gif_runaway.cpp)
    target_include_directories(ps2gifrunawaytest PRIVATE runtime/src)
    target_link_libraries(ps2gifrunawaytest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2gifrunawaytest PRIVATE synchronization)
    endif()
    # VIF1 holds a program started by MSCAL until the UNPACKs behind it are done, and PS2_VIF_DEFER=0 starts it at the MSCAL (public issue 69), no game
    # needed: ninja ps2vifdefertest, run it twice (once with the argument off)
    add_executable(ps2vifdefertest EXCLUDE_FROM_ALL tests/vif_defer.cpp)
    target_include_directories(ps2vifdefertest PRIVATE runtime/src)
    target_link_libraries(ps2vifdefertest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2vifdefertest PRIVATE synchronization)
    endif()
    # Export EEmem and IOPmem pointers in ELF executables' dynamic symbol table (issue #133). On Windows __declspec(dllexport)
    # populates the PE export directory automatically, and on macOS default-visibility globals are exported in Mach-O.
    function(ps2_export_mem_symbols target)
        if(UNIX AND NOT APPLE AND NOT EMSCRIPTEN)
            include(CheckLinkerFlag)
            check_linker_flag(CXX "-Wl,--export-dynamic-symbol=EEmem" PS2_HAS_EXPORT_DYNAMIC_SYMBOL)
            if(PS2_HAS_EXPORT_DYNAMIC_SYMBOL)
                target_link_options(${target} PRIVATE -Wl,--export-dynamic-symbol=EEmem -Wl,--export-dynamic-symbol=IOPmem)
            else()
                # An older linker takes the two names from a file. Not -rdynamic: it gives out some 9,000 names, and a library of
                # live-translated code could then end up with the runner's functions in place of its own.
                # The name has no folder: the linker starts in this one, and -Wl, would split a path with a comma.
                file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/mem_export.list" "{ EEmem; IOPmem; };\n")
                target_link_options(${target} PRIVATE -Wl,--dynamic-list=mem_export.list)
            endif()
        endif()
    endfunction()

    # QFSRV (mmi.hpp) equals the byte-buffer form it replaced for every shift amount, also written over its inputs, no game needed: ninja ps2mmitest
    add_executable(ps2mmitest EXCLUDE_FROM_ALL tests/mmi_qfsrv.cpp)
    target_link_libraries(ps2mmitest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2mmitest PRIVATE synchronization)
    endif()
    # PCSX2-compatible EEmem and IOPmem pointer exports (issue #133), no game needed: ninja ps2memexporttest
    add_executable(ps2memexporttest EXCLUDE_FROM_ALL tests/mem_export.cpp host/mem_export.cpp)
    target_include_directories(ps2memexporttest PRIVATE runtime/src)
    target_compile_options(ps2memexporttest PRIVATE -Wall -Wextra)
    target_link_libraries(ps2memexporttest PRIVATE ps2runtime)
    if(WIN32)
        target_link_libraries(ps2memexporttest PRIVATE synchronization)
    else()
        target_link_libraries(ps2memexporttest PRIVATE ${CMAKE_DL_LIBS})
    endif()
    ps2_export_mem_symbols(ps2memexporttest)
endif()

if(PS2_GENERATED)
    file(GLOB PS2_UNITS CONFIGURE_DEPENDS "${PS2_GENERATED}/*.cpp")
    add_library(ps2game STATIC ${PS2_UNITS})
    # a unit that crashed the compiler is built with lower optimisation (scripts/build_units.sh); no list, no change
    include("${CMAKE_SOURCE_DIR}/cmake/lowopt.cmake")
    ps2_lowopt_apply(ps2game)
    target_include_directories(ps2game PRIVATE "${PS2_GENERATED}")
    target_link_libraries(ps2game PUBLIC ps2runtime)
    target_compile_options(ps2game PRIVATE -Wno-unused-label -Wno-unused-variable)

    if(EMSCRIPTEN)
        set(PS2_WEB_ELF "" CACHE FILEPATH "Game executable preloaded as /game/core.elf")
        set(PS2_WEB_BOOT_FILE "" CACHE FILEPATH "Text file holding the argv[0] the game sees, preloaded as /game/boot.txt")
        set(PS2_WEB_PATCHES "" CACHE FILEPATH "Patch list the runtime writes into memory, preloaded as /game/patches.txt")
        add_executable(ps2web host/web.cpp)
        if(PS2_WEB_BOOT_FILE)
            target_link_options(ps2web PRIVATE "SHELL:--preload-file \"${PS2_WEB_BOOT_FILE}@/game/boot.txt\"")
        endif()
        if(PS2_WEB_PATCHES)
            target_link_options(ps2web PRIVATE "SHELL:--preload-file \"${PS2_WEB_PATCHES}@/game/patches.txt\"")
        endif()
        target_link_libraries(ps2web PRIVATE ps2game ps2runtime)
        target_link_options(ps2web PRIVATE --profiling-funcs -sJSPI -sALLOW_MEMORY_GROWTH=1 -sINITIAL_MEMORY=268435456 -sPTHREAD_POOL_SIZE=2 -sALLOW_TABLE_GROWTH=1 -lidbfs.js -sSTACK_SIZE=16777216 -sENVIRONMENT=web
            -sEXPORTED_FUNCTIONS=_main,_ps2web_pad,_ps2web_pad_connected,_ps2web_resize,_ps2web_gpu_ms,_ps2web_frames,_ps2web_primitives,_ps2web_audio_ring,_ps2web_audio_queued_ms,_ps2web_idle_ms,_ps2web_vu_interpreted,_ps2web_quick_state,_ps2web_video_options,_ps2web_stream
            -sEXPORTED_RUNTIME_METHODS=callMain,addRunDependency,removeRunDependency,HEAPU8,ENV
            --shell-file ${CMAKE_SOURCE_DIR}/web/shell.html --preload-file ${PS2_WEB_ELF}@/game/core.elf)
        set_target_properties(ps2web PROPERTIES SUFFIX ".html" LINK_DEPENDS ${CMAKE_SOURCE_DIR}/web/shell.html)
        return()
    endif()

    add_executable(ps2run host/main.cpp host/crash.cpp host/switch_file.cpp host/mem_export.cpp)  # crash.cpp: the lines a crash writes to the log; switch_file.cpp: switches.txt; mem_export.cpp: EEmem/IOPmem (#133)
    target_link_libraries(ps2run PRIVATE ps2game ps2runtime Threads::Threads)
    ps2_export_mem_symbols(ps2run)
    # The version in the log: port.sh writes build_stamp.h, and only this file sees its folder. An empty one is made when there is none, so
    # that ninja knows the file and compiles this source again once port.sh writes it.
    if(NOT EXISTS "${PS2_GENERATED}/build_stamp.h")
        file(WRITE "${PS2_GENERATED}/build_stamp.h" "")
    endif()
    target_sources(ps2run PRIVATE host/build_version.cpp)
    set_source_files_properties(host/build_version.cpp PROPERTIES INCLUDE_DIRECTORIES "${PS2_GENERATED}")
    if(PS2_NETPLAY)
        target_sources(ps2run PRIVATE host/lobby.cpp host/lobby_list.cpp host/lobby_meet.cpp host/netplay.cpp)
        ps2_link_librats(ps2run)
    endif()
    if(PS2_GS_PCSX2)
        ps2_link_pcsx2_gs(ps2run)
        target_compile_definitions(ps2run PRIVATE PS2_GS_PCSX2)  # host/main.cpp offers it to the runtime; PS2_GS=pcsx2 takes it
    endif()
    if(WIN32 AND PS2_PRESENT_CAPTURE)
        target_sources(ps2run PRIVATE tests/present_capture.cpp)  # for our own tests: PS2_CAPTURE_DIR=<folder> saves what the window is handed
        target_compile_definitions(ps2run PRIVATE PS2_PRESENT_CAPTURE)
    endif()
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64" AND NOT CMAKE_OSX_ARCHITECTURES MATCHES "arm64")
        # says it in one sentence when this PC lacks the AVX2 the rest was compiled for; itself compiled for any x86-64, whatever
        # $CXXFLAGS and scripts/cxx.sh ask for (these options come behind CMAKE_CXX_FLAGS)
        target_sources(ps2run PRIVATE host/cpu_check.cpp)
        set_source_files_properties(host/cpu_check.cpp PROPERTIES COMPILE_OPTIONS "-march=x86-64;-mno-avx")
    endif()
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
        target_sources(ps2run PRIVATE host/profile.cpp)
        target_compile_definitions(ps2run PRIVATE PS2_PROFILE)
        target_link_libraries(ps2run PRIVATE rt)  # timer_create lives in librt before glibc 2.34 (#197)
    elseif(WIN32 AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
        target_sources(ps2run PRIVATE host/profile_win.cpp)
        target_compile_definitions(ps2run PRIVATE PS2_PROFILE)
        target_link_libraries(ps2run PRIVATE winmm)
    endif()
    if(WIN32)
        target_link_libraries(ps2run PRIVATE ws2_32)
        # The main thread of a headless run (and the window thread) get 1 MB on Windows, 8 MB on Linux; the emulation thread's own
        # size is set in host/big_stack_thread.hpp. Untested on Windows (no Windows build on the Linux PC): the llvm-mingw linker
        # (lld) takes --stack,<bytes> as the stack reserve of the executable.
        # PS2_WIN_SMALL_STACK=ON (scripts/wine-bench.sh build --small-stack) builds the old way, with Windows' default 1 MB stacks, to
        # check that the test bench still sees the stack overflow of public issue 42 (docs/wine-bench.md).
        option(PS2_WIN_SMALL_STACK "Windows: no big stacks (the behaviour before lane boot-stack), only for the test bench" OFF)
        if(PS2_WIN_SMALL_STACK)
            target_compile_definitions(ps2run PRIVATE PS2_SMALL_STACK)
        else()
            target_link_options(ps2run PRIVATE -Wl,--stack,16777216)
        endif()
        # The program's icon (host/ps2run.rc: the crab of assets/icon.ico) for Explorer, shortcuts, the taskbar and the window.
        # Only when a resource compiler is found (llvm-mingw has llvm-windres as windres) and the icon file is there, so a build
        # without either still makes a working program, just without the icon.
        include(CheckLanguage)
        check_language(RC)
        if(CMAKE_RC_COMPILER AND EXISTS "${CMAKE_SOURCE_DIR}/assets/icon.ico")
            enable_language(RC)
            target_sources(ps2run PRIVATE host/ps2run.rc)
        endif()
        list(APPEND CMAKE_PREFIX_PATH "${CMAKE_SOURCE_DIR}/third_party/sdl2")
        set(SDL2_NO_MWINDOWS ON)
    endif()
    if(NOT PS2_REQUIRE_SDL2)
        find_package(SDL2 QUIET)
    endif()
    if(SDL2_FOUND AND NOT EMSCRIPTEN)
        target_sources(ps2run PRIVATE host/window.cpp host/mic.cpp host/keymap.cpp host/quickmenu.cpp host/stretch.cpp)
        target_compile_definitions(ps2run PRIVATE PS2_WINDOW)
        if(WIN32 AND PS2_WIN_STATIC AND TARGET SDL2::SDL2-static)
            target_link_libraries(ps2run PRIVATE SDL2::SDL2-static)
        else()
            target_link_libraries(ps2run PRIVATE SDL2::SDL2)
            if(WIN32)
                list(APPEND PS2_DLL_COPIES COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:SDL2::SDL2> $<TARGET_FILE_DIR:ps2run>)
            endif()
        endif()
        if(WIN32)
            # Microsoft's shader compiler for Direct3D 12 (scripts/fetch_dxc.sh): used when the two DLLs sit next to ps2run.exe,
            # FXC otherwise. Not shipped with the source: each PC downloads it.
            foreach(dxc_dll dxcompiler.dll dxil.dll)
                if(EXISTS "${CMAKE_SOURCE_DIR}/third_party/dxc/${dxc_dll}")
                    list(APPEND PS2_DLL_COPIES COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_SOURCE_DIR}/third_party/dxc/${dxc_dll}" $<TARGET_FILE_DIR:ps2run>)
                endif()
            endforeach()
            # The DLLs go next to ps2run.exe from a target of their own, not from a POST_BUILD step of ps2run: CMake joins post-build
            # commands into the link command as a nested cmd.exe /C "..." line, and a folder name with & ( or ) in it breaks that
            # nesting (the unquoted part reaches cmd.exe). A target of its own is one plain command line.
            if(PS2_DLL_COPIES)
                add_custom_target(ps2run_dlls ALL ${PS2_DLL_COPIES} VERBATIM)
                add_dependencies(ps2run ps2run_dlls)
            endif()
            # A window (GUI) program, so a double-click or a shortcut opens no console window (-mwindows; SDL2_NO_MWINDOWS above
            # keeps SDL's own package from adding it). The entry point still reaches main() in host/main.cpp, which gives stdout
            # and stderr back: a pipe or file of the parent as it is, else the console of the parent, else NUL.
            set_target_properties(ps2run PROPERTIES WIN32_EXECUTABLE ON)
        endif()
        # the game controller path tested with SDL's virtual controllers, no game needed: ninja -C build/native-<game> ps2padtest
        add_executable(ps2padtest EXCLUDE_FROM_ALL host/pad_test.cpp host/window.cpp host/mic.cpp host/keymap.cpp host/quickmenu.cpp host/stretch.cpp)
        target_include_directories(ps2padtest PRIVATE runtime/src)
        target_link_libraries(ps2padtest PRIVATE ps2runtime SDL2::SDL2 Threads::Threads)
        if(PS2_NETPLAY)
            target_sources(ps2padtest PRIVATE host/lobby.cpp host/lobby_list.cpp host/lobby_meet.cpp)
            ps2_link_librats(ps2padtest)
        endif()
        # the keys.ini widescreen line, no game and no window needed: ninja -C build/native-<game> ps2keymapwidescreentest
        add_executable(ps2keymapwidescreentest EXCLUDE_FROM_ALL tests/keymap_widescreen.cpp host/keymap.cpp)
        target_include_directories(ps2keymapwidescreentest PRIVATE runtime/src host)
        target_link_libraries(ps2keymapwidescreentest PRIVATE ps2runtime SDL2::SDL2)
        # who draws at a game's first start (the keys.ini renderer line), no game and no window needed: ninja ps2keymaprenderertest
        add_executable(ps2keymaprenderertest EXCLUDE_FROM_ALL tests/keymap_renderer.cpp host/keymap.cpp)
        target_include_directories(ps2keymaprenderertest PRIVATE runtime/src host)
        target_link_libraries(ps2keymaprenderertest PRIVATE ps2runtime SDL2::SDL2)
        # the quick menu's Deinterlace and Bilinear filter (rows, keys.ini lines): ninja ps2videofiltertest
        add_executable(ps2videofiltertest EXCLUDE_FROM_ALL tests/video_filter_test.cpp host/quickmenu.cpp host/keymap.cpp)
        target_include_directories(ps2videofiltertest PRIVATE runtime/src host)
        target_link_libraries(ps2videofiltertest PRIVATE ps2runtime SDL2::SDL2)
        # the quick menu's Sound page: volume, keys.ini lines, moving through it (tests/audio_menu.py runs it): ninja ps2audiomenutest
        add_executable(ps2audiomenutest EXCLUDE_FROM_ALL tests/audio_menu_test.cpp host/window.cpp host/mic.cpp host/keymap.cpp host/quickmenu.cpp host/stretch.cpp)
        target_include_directories(ps2audiomenutest PRIVATE runtime/src host)
        target_link_libraries(ps2audiomenutest PRIVATE ps2runtime SDL2::SDL2 Threads::Threads)
        if(PS2_NETPLAY)
            target_sources(ps2audiomenutest PRIVATE host/lobby.cpp host/lobby_list.cpp host/lobby_meet.cpp)
            ps2_link_librats(ps2audiomenutest)
        endif()
        # the folding of repeated log lines, no game and no window needed: ninja ps2logfoldtest
        add_executable(ps2logfoldtest EXCLUDE_FROM_ALL tests/log_fold_test.cpp)
        target_include_directories(ps2logfoldtest PRIVATE runtime/src)
        # the keys.ini input_mode, controller_port1_* and pad_* bindings, no game and no window needed: ninja -C build/native-<game> ps2keymaptest
        add_executable(ps2keymaptest EXCLUDE_FROM_ALL tests/keymap_input_mode.cpp host/keymap.cpp)
        target_include_directories(ps2keymaptest PRIVATE runtime/src host)
        target_link_libraries(ps2keymaptest PRIVATE ps2runtime SDL2::SDL2)
        # the line "The classic renderer is slow at 4x" (host/slow_hint.hpp), made-up runs, no game and no window needed: ninja ps2slowhinttest
        add_executable(ps2slowhinttest EXCLUDE_FROM_ALL tests/slow_hint_test.cpp host/quickmenu.cpp)
        target_include_directories(ps2slowhinttest PRIVATE host)
        # fast forward (host/fast_forward.hpp and its part of the sound pipe) in virtual time, no game and no window needed: ninja ps2fastforwardtest
        add_executable(ps2fastforwardtest EXCLUDE_FROM_ALL tests/fast_forward_test.cpp host/stretch.cpp)
        target_include_directories(ps2fastforwardtest PRIVATE host)
        # its key in keys.ini: ninja ps2fastforwardkeystest
        add_executable(ps2fastforwardkeystest EXCLUDE_FROM_ALL tests/fast_forward_keys_test.cpp host/keymap.cpp)
        target_include_directories(ps2fastforwardkeystest PRIVATE runtime/src host)
        target_link_libraries(ps2fastforwardkeystest PRIVATE ps2runtime SDL2::SDL2)
        # the quick menu controls page, 3s countdown capture, defaults popup, and K+M vs controller isolation
        add_executable(ps2quickmenuinputtest EXCLUDE_FROM_ALL tests/quickmenu_input_test.cpp host/quickmenu.cpp host/keymap.cpp)
        target_include_directories(ps2quickmenuinputtest PRIVATE runtime/src host)
        target_link_libraries(ps2quickmenuinputtest PRIVATE ps2runtime SDL2::SDL2)
    endif()
endif()
