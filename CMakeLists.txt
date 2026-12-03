# ==============================================================================
#  Project SWAN (Cygnus Constellation)  -  CMake build
#  Windows 10/11 x64 | MSVC 2019+ (VS Code "CMake Tools") or MinGW-w64 | C++17/20
#
#  Layout
#    CMakeLists.txt
#    src/        SwanLicense.h SwanSecurity.h SwanDataStructures.h SwanMemory.h SwanIntent.h
#                SwanSystemController.h SwanGemini.h SwanVad.h SwanVoice.h SwanAgent.h
#                Swan3DRenderer.h SwanLocalization.h SwanGuide.h SwanHUD.h main.cpp
#    tools/      swan_keygen.cpp                     license issuer (internal, never shipped)
#    tests/      swan_security_selftest.cpp (Windows)  swan_structures_test.cpp  swan_intent_test.cpp  swan_vad_test.cpp
#    license_keys/   (auto-created, MUST be git-ignored and backed up offline)
#
#  Quick start (VS Code: install "CMake Tools", pick the kit / preset, press Build)
#    cmake --preset msvc          &&  cmake --build --preset msvc-release
#    cmake --preset mingw-release &&  cmake --build --preset mingw-release
#
#  Issue a license for a customer after building:
#    build/mingw-release/swan_keygen (or build/msvc/Release/swan_keygen.exe) issue --keydir license_keys --days 365 --note "Customer"
# ==============================================================================
cmake_minimum_required(VERSION 3.21)

project(SWAN VERSION 1.0.0 LANGUAGES C CXX RC)

if(NOT WIN32)
  message(FATAL_ERROR "SWAN targets Windows 10/11 only (Win32 API, DPAPI, CNG, SAPI).")
endif()

# ---- options -----------------------------------------------------------------
set(SWAN_CXX_STANDARD 17 CACHE STRING "C++ standard to build SWAN with (17 or 20)")
set_property(CACHE SWAN_CXX_STANDARD PROPERTY STRINGS 17 20)
option(SWAN_BUILD_TESTS  "Build the security/license self-test" ON)
option(SWAN_ENABLE_LTO   "Link-time optimisation in Release"     ON)
set(SWAN_LICENSE_KEY_DIR "${CMAKE_SOURCE_DIR}/license_keys" CACHE PATH
    "Directory holding license_private.blob (secret!). Reuse the SAME dir for every release.")

set(CMAKE_CXX_STANDARD ${SWAN_CXX_STANDARD})
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)            # clangd / cpptools in VS Code
set(CMAKE_POSITION_INDEPENDENT_CODE OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

# ---- static runtime (set BEFORE any dependency is added so they follow) ---------
if(MSVC)
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")   # /MT, /MTd
  set(CURL_STATIC_CRT ON CACHE BOOL "" FORCE)
else()
  set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -static -static-libgcc -static-libstdc++")
endif()

# ---- dependency policy ----------------------------------------------------------
include(FetchContent)
set(FETCHCONTENT_QUIET OFF)
set(FETCHCONTENT_UPDATES_DISCONNECTED ON)        # no network round-trip on re-configure
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)

# GLFW
set(GLFW_BUILD_DOCS OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(GLFW_INSTALL OFF CACHE BOOL "" FORCE)
set(USE_MSVC_RUNTIME_LIBRARY_DLL OFF CACHE BOOL "" FORCE)

# cpr (+ libcurl, Windows Schannel TLS = no OpenSSL to ship)
set(CPR_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(CPR_USE_SYSTEM_CURL OFF CACHE BOOL "" FORCE)
set(CPR_ENABLE_SSL ON CACHE BOOL "" FORCE)
set(CPR_FORCE_WINSSL_BACKEND ON CACHE BOOL "" FORCE)
set(CURL_USE_LIBPSL OFF CACHE BOOL "" FORCE)         # no cookie public-suffix list needed
set(CPR_USE_SYSTEM_LIB_PSL ON CACHE BOOL "" FORCE)    # "ON" = do not build libpsl => no Meson dependency
set(ENABLE_MANUAL OFF CACHE BOOL "" FORCE)            # skip curl man-pages (no Perl needed)
set(CMAKE_WARN_DEPRECATED OFF CACHE BOOL "" FORCE)    # silence old CMake warnings in third-party deps

# nlohmann/json
set(JSON_BuildTests OFF CACHE BOOL "" FORCE)
set(JSON_Install OFF CACHE BOOL "" FORCE)

# All versions are pinned for reproducible builds.
FetchContent_Declare(glfw
  GIT_REPOSITORY https://github.com/glfw/glfw.git
  GIT_TAG        3.4
  GIT_SHALLOW    ON)

FetchContent_Declare(imgui
  GIT_REPOSITORY https://github.com/ocornut/imgui.git
  GIT_TAG        v1.91.9b
  GIT_SHALLOW    ON)

# ImNodes has no release compatible with current ImGui; this commit is verified against v1.91.9b.
FetchContent_Declare(imnodes
  GIT_REPOSITORY https://github.com/Nelarius/imnodes.git
  GIT_TAG        2d0c280b07b2f62b120034811cc6e41251673961
  SOURCE_SUBDIR  swan_no_cmake)                  # populate only; we build it ourselves against ImGui

FetchContent_Declare(cpr
  GIT_REPOSITORY https://github.com/libcpr/cpr.git
  GIT_TAG        1.12.0
  GIT_SHALLOW    ON)

FetchContent_Declare(nlohmann_json
  URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE)

FetchContent_Declare(miniaudio
  GIT_REPOSITORY https://github.com/mackron/miniaudio.git
  GIT_TAG        0.11.24
  GIT_SHALLOW    ON
  SOURCE_SUBDIR  swan_no_cmake)

# GUI/network/audio dependencies are only needed once src/main.cpp exists (File 8).
set(SWAN_HAS_APP FALSE)
if(EXISTS "${CMAKE_SOURCE_DIR}/src/main.cpp")
  set(SWAN_HAS_APP TRUE)
  FetchContent_MakeAvailable(glfw imgui imnodes cpr nlohmann_json miniaudio)
endif()

# ---- common build options ---------------------------------------------------------
add_library(swan_build_options INTERFACE)
target_compile_features(swan_build_options INTERFACE cxx_std_${SWAN_CXX_STANDARD})
target_compile_definitions(swan_build_options INTERFACE
  WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS
  _WIN32_WINNT=0x0A00 WINVER=0x0A00 NTDDI_VERSION=0x0A000000)
if(MSVC)
  target_compile_options(swan_build_options INTERFACE /utf-8 /W4 /permissive- /Zc:__cplusplus /EHsc /MP)
else()
  target_compile_options(swan_build_options INTERFACE -Wall -Wextra -Wpedantic -finput-charset=UTF-8 -fexec-charset=UTF-8)
endif()

# Windows system libraries used by SWAN's own code.
set(SWAN_WIN_LIBS bcrypt crypt32 advapi32 shell32 ole32 oleaut32 uuid user32 gdi32 pdh psapi shlwapi winmm version dwmapi)

# ---- license key tool + generated public key ----------------------------------------
add_executable(swan_keygen tools/swan_keygen.cpp)
target_include_directories(swan_keygen PRIVATE src)
target_compile_definitions(swan_keygen PRIVATE SWAN_LICENSE_ISSUER_BUILD=1)
target_link_libraries(swan_keygen PRIVATE swan_build_options ${SWAN_WIN_LIBS})

set(SWAN_GEN_DIR "${CMAKE_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${SWAN_GEN_DIR}" "${SWAN_LICENSE_KEY_DIR}")
add_custom_command(
  OUTPUT  "${SWAN_GEN_DIR}/SwanLicensePubKey.h"
  COMMAND swan_keygen init --keydir "${SWAN_LICENSE_KEY_DIR}" --out "${SWAN_GEN_DIR}/SwanLicensePubKey.h"
  DEPENDS swan_keygen
  COMMENT "Embedding SWAN license PUBLIC key (private key stays in ${SWAN_LICENSE_KEY_DIR})"
  VERBATIM)
add_custom_target(swan_license_pubkey DEPENDS "${SWAN_GEN_DIR}/SwanLicensePubKey.h")

# ---- swan_core: header-only modules + system libs ------------------------------------
add_library(swan_core INTERFACE)
add_dependencies(swan_core swan_license_pubkey)
target_include_directories(swan_core INTERFACE "${CMAKE_SOURCE_DIR}/src" "${SWAN_GEN_DIR}")
target_link_libraries(swan_core INTERFACE swan_build_options ${SWAN_WIN_LIBS})

# ---- self-test ------------------------------------------------------------------------
if(SWAN_BUILD_TESTS AND EXISTS "${CMAKE_SOURCE_DIR}/tests/swan_security_selftest.cpp")
  enable_testing()
  add_executable(swan_security_selftest tests/swan_security_selftest.cpp)
  target_include_directories(swan_security_selftest PRIVATE src)
  target_compile_definitions(swan_security_selftest PRIVATE SWAN_LICENSE_ISSUER_BUILD=1)
  target_link_libraries(swan_security_selftest PRIVATE swan_build_options ${SWAN_WIN_LIBS})
  add_test(NAME swan_security_selftest COMMAND swan_security_selftest)
endif()

# ---- pure-logic unit tests (data structures, intent parser, voice VAD) -----------------------
if(SWAN_BUILD_TESTS)
  enable_testing()
  foreach(t swan_structures_test swan_intent_test swan_vad_test)
    if(EXISTS "${CMAKE_SOURCE_DIR}/tests/${t}.cpp")
      add_executable(${t} tests/${t}.cpp)
      target_include_directories(${t} PRIVATE src)
      target_link_libraries(${t} PRIVATE swan_build_options)
      add_test(NAME ${t} COMMAND ${t})
    endif()
  endforeach()
endif()

# ---- the application (activates once src/main.cpp is delivered) --------------------------
if(SWAN_HAS_APP)
  # Dear ImGui (+ GLFW & OpenGL3 backends)
  find_package(OpenGL REQUIRED)
  add_library(swan_imgui STATIC
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_glfw.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_opengl3.cpp)
  target_include_directories(swan_imgui PUBLIC ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends)
  target_compile_definitions(swan_imgui PUBLIC IMGUI_DEFINE_MATH_OPERATORS)
  target_link_libraries(swan_imgui PUBLIC glfw OpenGL::GL)

  # ImNodes
  add_library(swan_imnodes STATIC ${imnodes_SOURCE_DIR}/imnodes.cpp)
  target_include_directories(swan_imnodes PUBLIC ${imnodes_SOURCE_DIR})
  target_link_libraries(swan_imnodes PUBLIC swan_imgui)

  # miniaudio: compiled once here, so SwanVoice.h only needs the header (no ODR trouble).
  file(WRITE "${SWAN_GEN_DIR}/miniaudio_impl.cpp"
       "#define MINIAUDIO_IMPLEMENTATION\n#include \"miniaudio.h\"\n")
  add_library(swan_miniaudio STATIC "${SWAN_GEN_DIR}/miniaudio_impl.cpp")
  target_include_directories(swan_miniaudio PUBLIC ${miniaudio_SOURCE_DIR})

  # Manifest: UTF-8 code page, long paths, DPI awareness, Win10/11 compatibility, asInvoker.
  file(WRITE "${SWAN_GEN_DIR}/swan.manifest" [=[<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<assembly xmlns="urn:schemas-microsoft-com:asm.v1" manifestVersion="1.0">
  <trustInfo xmlns="urn:schemas-microsoft-com:asm.v3"><security><requestedPrivileges>
    <requestedExecutionLevel level="asInvoker" uiAccess="false"/>
  </requestedPrivileges></security></trustInfo>
  <compatibility xmlns="urn:schemas-microsoft-com:compatibility.v1"><application>
    <supportedOS Id="{8e0f7a12-bfb3-4fe8-b9a5-48fd50a15a9a}"/>
  </application></compatibility>
  <application xmlns="urn:schemas-microsoft-com:asm.v3"><windowsSettings>
    <activeCodePage xmlns="http://schemas.microsoft.com/SMI/2019/WindowsSettings">UTF-8</activeCodePage>
    <longPathAware xmlns="http://schemas.microsoft.com/SMI/2016/WindowsSettings">true</longPathAware>
    <dpiAwareness xmlns="http://schemas.microsoft.com/SMI/2016/WindowsSettings">PerMonitorV2</dpiAwareness>
  </windowsSettings></application>
</assembly>
]=])
  file(WRITE "${SWAN_GEN_DIR}/swan.rc" "1 24 \"swan.manifest\"\n")

  add_executable(SWAN WIN32 src/main.cpp "${SWAN_GEN_DIR}/swan.rc")
  set_target_properties(SWAN PROPERTIES WIN32_EXECUTABLE "$<NOT:$<CONFIG:Debug>>")  # Debug keeps a console
  target_link_libraries(SWAN PRIVATE
    swan_core swan_imgui swan_imnodes swan_miniaudio
    nlohmann_json::nlohmann_json cpr::cpr ${SWAN_WIN_LIBS})
  target_compile_definitions(SWAN PRIVATE SWAN_VERSION="${PROJECT_VERSION}")
  if(MSVC)
    target_link_options(SWAN PRIVATE /MANIFEST:NO /ENTRY:mainCRTStartup)   # RC embeds our manifest
    target_compile_options(SWAN PRIVATE /bigobj)                            # header-only modules + templates
  endif()
  if(SWAN_ENABLE_LTO)
    set_property(TARGET SWAN PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
  endif()

  # Ship fonts/assets next to the exe when present (Cairo-Regular.ttf for Arabic).
  if(EXISTS "${CMAKE_SOURCE_DIR}/assets")
    add_custom_command(TARGET SWAN POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_SOURCE_DIR}/assets" "$<TARGET_FILE_DIR:SWAN>/assets")
    install(DIRECTORY "${CMAKE_SOURCE_DIR}/assets" DESTINATION .)
  endif()
  # Voice pipeline self-test: keys (AIza / AQ.), STT WAV format, VAD, Female/Male TTS switching.
  #   swan_voice_test.exe            offline checks (also run by ctest)
  #   swan_voice_test.exe --live     + real Gemini auth ping, Salma/Shakir TTS and TTS->STT round trip
  if(SWAN_BUILD_TESTS AND EXISTS "${CMAKE_SOURCE_DIR}/tests/swan_voice_test.cpp")
    enable_testing()
    add_executable(swan_voice_test tests/swan_voice_test.cpp)
    target_link_libraries(swan_voice_test PRIVATE swan_core swan_miniaudio nlohmann_json::nlohmann_json cpr::cpr ${SWAN_WIN_LIBS})
    if(MSVC)
      target_link_options(swan_voice_test PRIVATE /MANIFEST:NO)
      target_compile_options(swan_voice_test PRIVATE /bigobj)
    endif()
    add_test(NAME swan_voice_test COMMAND swan_voice_test)
  endif()

  install(TARGETS SWAN RUNTIME DESTINATION .)     # installer.iss packages this
else()
  message(STATUS "src/main.cpp not found yet: building swan_keygen + self-test only (GUI deps skipped).")
endif()

message(STATUS "SWAN ${PROJECT_VERSION} | C++${SWAN_CXX_STANDARD} | ${CMAKE_CXX_COMPILER_ID} | license keys: ${SWAN_LICENSE_KEY_DIR}")
