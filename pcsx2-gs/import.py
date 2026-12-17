#!/usr/bin/env python3
# Part of ps2-native-recomp, GPL-3.0-or-later.
"""Copy the files we use from a checkout of a PCSX2 release into this folder, unchanged.

    python pcsx2-gs/import.py <pcsx2 checkout>

It overwrites our changes (CHANGES.txt). Taking in a newer release, on a scratch branch:
  1. run this with a checkout of the release VERSION.txt names, commit: the files without our changes
  2. run it with a checkout of the new release, commit
  3. back on the work branch: git diff <commit 1> <commit 2> -- pcsx2-gs | git apply --3way
A file the new release needs in addition shows up as a compile error; add it below, and to cmake/pcsx2-gs.cmake if it is compiled.
"""
import pathlib
import shutil
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent

# Paths inside PCSX2's tree; globs allowed. A leading "!" takes files out again.
FILES = """
COPYING.GPLv3

pcsx2/GS/*.cpp
pcsx2/GS/*.h
!pcsx2/GS/GSCapture.cpp
!pcsx2/GS/GSLzma.cpp
!pcsx2/GS/GSPng.cpp
pcsx2/GS/Renderers/Common/*
pcsx2/GS/Renderers/HW/*
pcsx2/GS/Renderers/Null/*
pcsx2/GS/Renderers/DX11/*
pcsx2/GS/Renderers/DX12/*
pcsx2/GS/Renderers/Vulkan/*
pcsx2/GS/Renderers/SW/GSDrawScanline.cpp
pcsx2/GS/Renderers/SW/GSDrawScanline.h
pcsx2/GS/Renderers/SW/GSRasterizer.cpp
pcsx2/GS/Renderers/SW/GSRasterizer.h
pcsx2/GS/Renderers/SW/GSRendererSW.cpp
pcsx2/GS/Renderers/SW/GSRendererSW.h
pcsx2/GS/Renderers/SW/GSScanlineEnvironment.h
pcsx2/GS/Renderers/SW/GSTextureCacheSW.cpp
pcsx2/GS/Renderers/SW/GSTextureCacheSW.h
pcsx2/GS/Renderers/SW/GSVertexSW.h

pcsx2/Config.h
pcsx2/Pcsx2Config.cpp
pcsx2/Host.h
pcsx2/Host/AudioStreamTypes.h
pcsx2/PrecompiledHeader.h
pcsx2/ShaderCacheVersion.h

bin/resources/shaders/common/*
!bin/resources/shaders/common/fxaa.fx
bin/resources/shaders/dx11/*
bin/resources/shaders/vulkan/*

common/AlignedMalloc.cpp
common/AlignedMalloc.h
common/Assertions.cpp
common/Assertions.h
common/BitUtils.h
common/Console.cpp
common/Console.h
common/CrashHandler.h
common/DynamicLibrary.cpp
common/DynamicLibrary.h
common/EnumOps.h
common/Error.cpp
common/Error.h
common/FPControl.h
common/FastJmp.h
common/FileSystem.cpp
common/FileSystem.h
common/HashCombine.h
common/HeapArray.h
common/HeterogeneousContainers.h
common/HostSys.cpp
common/HostSys.h
common/Image.h
common/LRUCache.h
common/MD5Digest.cpp
common/MD5Digest.h
common/Path.h
common/Pcsx2Defs.h
common/Pcsx2Types.h
common/ProgressCallback.h
common/ReadbackSpinManager.cpp
common/ReadbackSpinManager.h
common/RedtapeWilCom.h
common/RedtapeWindows.h
common/ScopedGuard.h
common/Semaphore.cpp
common/SettingsInterface.h
common/SettingsWrapper.cpp
common/SettingsWrapper.h
common/SingleRegisterTypes.h
common/SmallString.cpp
common/SmallString.h
common/StringUtil.cpp
common/StringUtil.h
common/TextureDecompress.cpp
common/TextureDecompress.h
common/Threading.h
common/Timer.cpp
common/Timer.h
common/VectorIntrin.h
common/WindowInfo.cpp
common/WindowInfo.h
common/WrappedMemCopy.h
common/boost_spsc_queue.hpp
common/Linux/LnxHostSys.cpp
common/Linux/LnxThreads.cpp
common/Windows/WinHostSys.cpp
common/Windows/WinThreads.cpp

3rdparty/d3d12memalloc/LICENSE.txt
3rdparty/d3d12memalloc/NOTICES.txt
3rdparty/d3d12memalloc/include/*
3rdparty/d3d12memalloc/src/*
3rdparty/fast_float/LICENSE*
3rdparty/fast_float/include/fast_float/*
3rdparty/fmt/LICENSE*
3rdparty/fmt/include/fmt/*
3rdparty/fmt/src/format.cc
3rdparty/include/IconsFontAwesome.h
3rdparty/include/xxhash.h
3rdparty/vulkan/LICENSE*
3rdparty/vulkan/include/vk_mem_alloc.h
3rdparty/vulkan/include/vk_video/*
3rdparty/vulkan/include/vulkan/vk_platform.h
3rdparty/vulkan/include/vulkan/vulkan.h
3rdparty/vulkan/include/vulkan/vulkan_core.h
3rdparty/vulkan/include/vulkan/vulkan_metal.h
3rdparty/vulkan/include/vulkan/vulkan_wayland.h
3rdparty/vulkan/include/vulkan/vulkan_win32.h
3rdparty/vulkan/include/vulkan/vulkan_xlib.h
3rdparty/winwil/LICENSE
3rdparty/winwil/include/wil/com.h
3rdparty/winwil/include/wil/common.h
3rdparty/winwil/include/wil/resource.h
3rdparty/winwil/include/wil/result.h
3rdparty/winwil/include/wil/result_macros.h
3rdparty/winwil/include/wil/win32_helpers.h
3rdparty/winwil/include/wil/wistd_*.h
"""


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    src = pathlib.Path(sys.argv[1]).resolve()
    take = set()
    for line in FILES.split():
        found = {p for p in src.glob(line.lstrip("!")) if p.is_file()}
        if not found:
            print("not found:", line)
        take = take - found if line.startswith("!") else take | found
    for old in ("pcsx2", "common", "bin", "3rdparty"):
        if (HERE / old).exists():
            shutil.rmtree(HERE / old)
    size = 0
    for path in sorted(take):
        to = HERE / path.relative_to(src)
        to.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(path, to)
        size += path.stat().st_size
    git = lambda *a: subprocess.run(["git", "-C", str(src), *a], capture_output=True, text=True, check=True).stdout.strip()
    (HERE / "VERSION.txt").write_text(f"PCSX2 {git('describe', '--tags')}\ncommit {git('rev-parse', 'HEAD')}\nhttps://github.com/PCSX2/pcsx2\n", newline="\n")
    print(f"{len(take)} files, {size / 1e6:.1f} MB")


main()
