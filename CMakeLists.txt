cmake_minimum_required(VERSION 3.20)
project(WVC LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Static CRT: the camera DLL is loaded into Zoom/Telegram/browsers, so it must not depend on an installed VC++ runtime.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

add_compile_options(/utf-8 /W3 /MP)
add_compile_definitions(WIN32 _CRT_SECURE_NO_WARNINGS UNICODE _UNICODE)

set(SC ${CMAKE_SOURCE_DIR}/third_party/softcam/src)

# --- DirectShow base classes (Microsoft, MIT) ---
add_library(baseclasses STATIC
    ${SC}/baseclasses/amfilter.cpp
    ${SC}/baseclasses/amvideo.cpp
    ${SC}/baseclasses/combase.cpp
    ${SC}/baseclasses/dllentry.cpp
    ${SC}/baseclasses/dllsetup.cpp
    ${SC}/baseclasses/mtype.cpp
    ${SC}/baseclasses/source.cpp
    ${SC}/baseclasses/winutil.cpp
    ${SC}/baseclasses/wxdebug.cpp
    ${SC}/baseclasses/wxlist.cpp
    ${SC}/baseclasses/wxutil.cpp
)
target_include_directories(baseclasses PUBLIC ${SC}/baseclasses)
target_compile_definitions(baseclasses PRIVATE NDEBUG _LIB)

# --- softcam core (tshino/softcam, MIT) ---
add_library(softcamcore STATIC
    ${SC}/softcamcore/DShowSoftcam.cpp
    ${SC}/softcamcore/FrameBuffer.cpp
    ${SC}/softcamcore/Misc.cpp
    ${SC}/softcamcore/SenderAPI.cpp
    ${SC}/softcamcore/Watchdog.cpp
    ${SC}/softcamcore/WvcLog.cpp
)
target_include_directories(softcamcore PUBLIC ${SC} ${SC}/softcamcore)
target_link_libraries(softcamcore PUBLIC baseclasses)
target_compile_definitions(softcamcore PRIVATE NDEBUG)

# --- camera DLL: WVCCam.dll (x64) / WVCCam32.dll (x86) ---
add_library(wvccam SHARED ${SC}/softcam/softcam.cpp ${SC}/softcam/softcam.def ${SC}/softcam/softcam.rc)
target_include_directories(wvccam PRIVATE ${SC}/softcam)
target_compile_definitions(wvccam PRIVATE NDEBUG)
target_link_libraries(wvccam PRIVATE softcamcore baseclasses strmiids winmm ole32 oleaut32 uuid user32 gdi32 advapi32)
if(CMAKE_SIZEOF_VOID_P EQUAL 8)
    set_target_properties(wvccam PROPERTIES OUTPUT_NAME WVCCam)
else()
    set_target_properties(wvccam PROPERTIES OUTPUT_NAME WVCCam32)
endif()

# --- the app (64-bit only) ---
if(CMAKE_SIZEOF_VOID_P EQUAL 8)
    # 0.18: shaders of the GPU path (app/gpu.hlsl) compiled by fxc from the Windows SDK into headers with bytecode
    get_filename_component(WVC_KITS_ROOT "[HKEY_LOCAL_MACHINE\\SOFTWARE\\Microsoft\\Windows Kits\\Installed Roots;KitsRoot10]" ABSOLUTE)
    set(WVC_SDK_VER "${CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION}")
    file(GLOB WVC_FXC_CANDIDATES "${WVC_KITS_ROOT}/bin/*/x64/fxc.exe" "C:/Program Files (x86)/Windows Kits/10/bin/*/x64/fxc.exe")
    list(SORT WVC_FXC_CANDIDATES)
    list(REVERSE WVC_FXC_CANDIDATES)
    find_program(WVC_FXC fxc
        HINTS "${WVC_KITS_ROOT}/bin/${WVC_SDK_VER}/x64" "C:/Program Files (x86)/Windows Kits/10/bin/${WVC_SDK_VER}/x64" "${WVC_KITS_ROOT}/bin/x64")
    if(NOT WVC_FXC AND WVC_FXC_CANDIDATES)
        list(GET WVC_FXC_CANDIDATES 0 WVC_FXC)
    endif()
    if(NOT WVC_FXC)
        message(FATAL_ERROR "fxc.exe (Windows SDK shader compiler) not found")
    endif()
    message(STATUS "WVC: fxc = ${WVC_FXC}, Windows SDK ${WVC_SDK_VER}")
    set(WVC_GEN ${CMAKE_BINARY_DIR}/gen)
    file(MAKE_DIRECTORY ${WVC_GEN})
    add_custom_command(OUTPUT ${WVC_GEN}/gpu_vs.h ${WVC_GEN}/gpu_ps.h
        COMMAND "${WVC_FXC}" /nologo /T vs_4_0 /E VSMain /O3 /Vn g_gpuVS /Fh "${WVC_GEN}/gpu_vs.h" "${CMAKE_SOURCE_DIR}/app/gpu.hlsl"
        COMMAND "${WVC_FXC}" /nologo /T ps_4_0 /E PSMain /O3 /Vn g_gpuPS /Fh "${WVC_GEN}/gpu_ps.h" "${CMAKE_SOURCE_DIR}/app/gpu.hlsl"
        DEPENDS ${CMAKE_SOURCE_DIR}/app/gpu.hlsl
        COMMENT "fxc: app/gpu.hlsl")
    add_executable(WVC WIN32 app/ui_main.cpp app/ui_props.cpp app/ui_settings.cpp app/model.cpp app/render.cpp
        app/inputs.cpp app/h264.cpp app/util.cpp app/transition.cpp app/log.cpp app/update.cpp app/undo.cpp app/docks.cpp
        app/fastimg.cpp app/capture.cpp app/audio.cpp app/crash.cpp app/report.cpp app/gpu.cpp app/wgc.cpp
        ${WVC_GEN}/gpu_vs.h ${WVC_GEN}/gpu_ps.h app/app.rc app/app.manifest)
    target_include_directories(WVC PRIVATE ${WVC_GEN})
    # C++/WinRT headers for Windows Graphics Capture (wgc.cpp); usually already on the include path of Visual Studio
    if(EXISTS "${WVC_KITS_ROOT}/Include/${WVC_SDK_VER}/cppwinrt")
        target_include_directories(WVC PRIVATE "${WVC_KITS_ROOT}/Include/${WVC_SDK_VER}/cppwinrt")
        message(STATUS "WVC: C++/WinRT from ${WVC_KITS_ROOT}/Include/${WVC_SDK_VER}/cppwinrt")
    endif()
    # C++20 for wgc.cpp only: C++/WinRT of the Windows SDK uses <coroutine> there (C++17 would need the deprecated /await)
    set_source_files_properties(app/wgc.cpp PROPERTIES COMPILE_OPTIONS "/permissive-;/bigobj;/std:c++20")
    target_compile_definitions(WVC PRIVATE NOMINMAX)
    # 0.17: WVC.pdb (CI artifact only, not in WVC.zip) — turns «WVC.exe+0x1234» from a crash line / dump into a source line
    target_compile_options(WVC PRIVATE /Zi)
    target_link_options(WVC PRIVATE /DEBUG /OPT:REF /OPT:ICF)
    target_link_libraries(WVC PRIVATE user32 gdi32 shell32 advapi32 comctl32 ole32 dwmapi comdlg32 windowscodecs uxtheme mfplat mf mfreadwrite mfuuid ws2_32 iphlpapi msimg32 winhttp strmiids winmm d3d11 dxgi version runtimeobject)
    add_dependencies(WVC wvccam)
endif()
