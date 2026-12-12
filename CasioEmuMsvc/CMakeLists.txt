cmake_minimum_required(VERSION 3.16...3.22)

project(CasioEmuMsvc)
include(FetchContent)

# Platform tag detection (cmake/CasioPlatform.cmake at the repository root).
list(APPEND CMAKE_MODULE_PATH "${CMAKE_SOURCE_DIR}/cmake")
include(CasioPlatform)
#set(CMAKE_MESSAGE_LOG_LEVEL NOTICE)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED True)
option(CASIOEMU_WEB "Build the Emscripten/WebAssembly version" OFF)
option(CASIOEMU_CORE_WEB "Build the Emscripten/WebAssembly core API" OFF)
option(CASIOEMU_WEB_DEBUG_INFO "Enable heavier Emscripten runtime and source-map diagnostics" OFF)
option(CASIOEMU_ENABLE_SENTRY "Build the bundled Sentry/Crashpad crash reporter" ON)
option(CASIOEMU_BUILD_SETTINGS_TESTS "Build the settings/theme smoke self-check" OFF)
option(CASIOEMU_PLUGIN_TESTS "Build the plugin loader smoke test and register it with CTest" ON)
# eps6800 adapter smoke: deterministic, GUI-free CPU-adapter regression suite.
# Off by default (like the settings smoke); enable with
# -DCASIOEMU_BUILD_EPS6800_TESTS=ON to build + register it with CTest.
option(CASIOEMU_BUILD_EPS6800_TESTS "Build and register the eps6800 adapter smoke self-check" OFF)

if(CASIOEMU_CORE_WEB)
    set(CASIOEMU_WEB ON CACHE BOOL "Core web builds use the Emscripten/WebAssembly pipeline" FORCE)
endif()

if(EMSCRIPTEN OR CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    set(CASIOEMU_WEB ON CACHE BOOL "Build the Emscripten/WebAssembly version" FORCE)
    set(BUILD_EXECUTABLE ON CACHE BOOL "Web builds produce an executable html/js/wasm bundle" FORCE)
endif()

#set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fms-extensions")
# set(CMAKE_CXX_EXTENSIONS OFF)
set(SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src")
set(THIRD_PARTY_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party")
# V_BUILDALL: the committed `asmjit` entry is an absolute symlink to a
# macOS-only path; it dangles on the Pi and in fresh clones, so a clean
# configure fails at CMakeLists.txt:199. Prefer the vendored `asmjit-src`
# tree when it is the one that actually contains CMakeLists.txt.
set(ASMJIT_DIR "${THIRD_PARTY_DIR}/asmjit")
if(NOT EXISTS "${ASMJIT_DIR}/CMakeLists.txt"
   AND EXISTS "${THIRD_PARTY_DIR}/asmjit-src/CMakeLists.txt")
    set(ASMJIT_DIR "${THIRD_PARTY_DIR}/asmjit-src")
endif()
set(MINIZ_DIR "${THIRD_PARTY_DIR}/miniz")
set(TINYXML2_DIR "${THIRD_PARTY_DIR}/tinyxml2")
set(TEMP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/temp")
set(GUI_FONT_SUBSET "${TEMP_DIR}/generated/fonts/CasioEmuGuiCJKSubset.otf")

# Vendored PUC Lua 5.4.8 (repository root) is the in-process engine for
# data-only `type: script` plugins.  It is compiled into the app at build time
# with the instruction-budget patch; script plugins contain text only, so no
# dlopen / JIT is needed and iPadOS/iOS installs remain valid.
set(LUA_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../lua_config_convert/lua-5.4.8")
if(NOT EXISTS "${LUA_ROOT}/CMakeLists.txt")
    message(FATAL_ERROR "Vendored Lua 5.4.8 not found at ${LUA_ROOT}")
endif()
add_subdirectory("${LUA_ROOT}" "${CMAKE_CURRENT_BINARY_DIR}/lua-5.4.8")
file(GLOB GUI_FONT_LOCALE_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/locales/*.lc")

if(NOT DEFINED CASIOEMU_ONLINE_BUILD_KEY_ID AND DEFINED ENV{CASIOEMU_ONLINE_BUILD_KEY_ID})
    set(CASIOEMU_ONLINE_BUILD_KEY_ID "$ENV{CASIOEMU_ONLINE_BUILD_KEY_ID}")
endif()
if(NOT DEFINED CASIOEMU_ONLINE_BUILD_KEY_B64 AND DEFINED ENV{CASIOEMU_ONLINE_BUILD_KEY_B64})
    set(CASIOEMU_ONLINE_BUILD_KEY_B64 "$ENV{CASIOEMU_ONLINE_BUILD_KEY_B64}")
endif()
if(NOT DEFINED CASIOEMU_ONLINE_SERVER_KEY_ID AND DEFINED ENV{CASIOEMU_ONLINE_SERVER_KEY_ID})
    set(CASIOEMU_ONLINE_SERVER_KEY_ID "$ENV{CASIOEMU_ONLINE_SERVER_KEY_ID}")
endif()
if(NOT DEFINED CASIOEMU_ONLINE_SERVER_PUBLIC_KEY_B64 AND DEFINED ENV{CASIOEMU_ONLINE_SERVER_PUBLIC_KEY_B64})
    set(CASIOEMU_ONLINE_SERVER_PUBLIC_KEY_B64 "$ENV{CASIOEMU_ONLINE_SERVER_PUBLIC_KEY_B64}")
endif()
set(CASIOEMU_ONLINE_BUILD_KEY_ID "${CASIOEMU_ONLINE_BUILD_KEY_ID}" CACHE STRING "Online API build key id")
set(CASIOEMU_ONLINE_BUILD_KEY_B64 "${CASIOEMU_ONLINE_BUILD_KEY_B64}" CACHE STRING "Online API build key in base64url form")
set(CASIOEMU_ONLINE_SERVER_KEY_ID "${CASIOEMU_ONLINE_SERVER_KEY_ID}" CACHE STRING "Online API server signing key id")
set(CASIOEMU_ONLINE_SERVER_PUBLIC_KEY_B64 "${CASIOEMU_ONLINE_SERVER_PUBLIC_KEY_B64}" CACHE STRING "Online API Ed25519 server public key in base64url form")
if((CASIOEMU_ONLINE_BUILD_KEY_ID AND NOT CASIOEMU_ONLINE_BUILD_KEY_B64) OR
   (CASIOEMU_ONLINE_BUILD_KEY_B64 AND NOT CASIOEMU_ONLINE_BUILD_KEY_ID))
    message(FATAL_ERROR "Both CASIOEMU_ONLINE_BUILD_KEY_ID and CASIOEMU_ONLINE_BUILD_KEY_B64 must be configured together")
endif()
if(CASIOEMU_ONLINE_BUILD_KEY_ID)
    string(LENGTH "${CASIOEMU_ONLINE_BUILD_KEY_ID}" CASIOEMU_ONLINE_BUILD_KEY_ID_LENGTH)
    if(CASIOEMU_ONLINE_BUILD_KEY_ID_LENGTH GREATER 64 OR NOT CASIOEMU_ONLINE_BUILD_KEY_ID MATCHES "^[A-Za-z0-9._-]+$")
        message(FATAL_ERROR "CASIOEMU_ONLINE_BUILD_KEY_ID must be 1-64 characters using only letters, digits, dot, underscore, or hyphen")
    endif()
endif()
if(CASIOEMU_ONLINE_BUILD_KEY_B64)
    string(LENGTH "${CASIOEMU_ONLINE_BUILD_KEY_B64}" CASIOEMU_ONLINE_BUILD_KEY_LENGTH)
    if(CASIOEMU_ONLINE_BUILD_KEY_LENGTH LESS 43 OR NOT CASIOEMU_ONLINE_BUILD_KEY_B64 MATCHES "^[A-Za-z0-9_-]+$")
        message(FATAL_ERROR "CASIOEMU_ONLINE_BUILD_KEY_B64 must be an unpadded base64url value containing at least 32 bytes")
    endif()
endif()
if((CASIOEMU_ONLINE_SERVER_KEY_ID AND NOT CASIOEMU_ONLINE_SERVER_PUBLIC_KEY_B64) OR
   (CASIOEMU_ONLINE_SERVER_PUBLIC_KEY_B64 AND NOT CASIOEMU_ONLINE_SERVER_KEY_ID))
    message(FATAL_ERROR "Both CASIOEMU_ONLINE_SERVER_KEY_ID and CASIOEMU_ONLINE_SERVER_PUBLIC_KEY_B64 must be configured together")
endif()
if(CASIOEMU_ONLINE_SERVER_KEY_ID)
    string(LENGTH "${CASIOEMU_ONLINE_SERVER_KEY_ID}" CASIOEMU_ONLINE_SERVER_KEY_ID_LENGTH)
    if(CASIOEMU_ONLINE_SERVER_KEY_ID_LENGTH GREATER 64 OR NOT CASIOEMU_ONLINE_SERVER_KEY_ID MATCHES "^[A-Za-z0-9._-]+$")
        message(FATAL_ERROR "CASIOEMU_ONLINE_SERVER_KEY_ID must be 1-64 characters using only letters, digits, dot, underscore, or hyphen")
    endif()
endif()
if(CASIOEMU_ONLINE_SERVER_PUBLIC_KEY_B64)
    string(LENGTH "${CASIOEMU_ONLINE_SERVER_PUBLIC_KEY_B64}" CASIOEMU_ONLINE_SERVER_PUBLIC_KEY_LENGTH)
    if(NOT CASIOEMU_ONLINE_SERVER_PUBLIC_KEY_LENGTH EQUAL 43 OR NOT CASIOEMU_ONLINE_SERVER_PUBLIC_KEY_B64 MATCHES "^[A-Za-z0-9_-]+$")
        message(FATAL_ERROR "CASIOEMU_ONLINE_SERVER_PUBLIC_KEY_B64 must be an unpadded base64url Ed25519 public key containing exactly 32 bytes")
    endif()
endif()

function(casioemu_mask_base64url INPUT_VALUE OUTPUT_DATA OUTPUT_MASK OUTPUT_LENGTH)
    set(_alphabet "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_")
    string(LENGTH "${INPUT_VALUE}" _length)
    if(_length EQUAL 0)
        set(${OUTPUT_DATA} "0" PARENT_SCOPE)
        set(${OUTPUT_MASK} "0" PARENT_SCOPE)
        set(${OUTPUT_LENGTH} "0" PARENT_SCOPE)
        return()
    endif()
    set(_data "")
    set(_masks "")
    set(_separator "")
    math(EXPR _last "${_length} - 1")
    foreach(_index RANGE 0 ${_last})
        string(SUBSTRING "${INPUT_VALUE}" ${_index} 1 _character)
        string(FIND "${_alphabet}" "${_character}" _character_index)
        if(_character_index LESS 0)
            message(FATAL_ERROR "Cannot mask non-base64url character in CASIOEMU_ONLINE_BUILD_KEY_B64")
        endif()
        string(RANDOM LENGTH 1 ALPHABET "${_alphabet}" _mask_character)
        string(FIND "${_alphabet}" "${_mask_character}" _mask_index)
        math(EXPR _masked_index "${_character_index} ^ ${_mask_index}")
        string(APPEND _data "${_separator}${_masked_index}")
        string(APPEND _masks "${_separator}${_mask_index}")
        set(_separator ", ")
    endforeach()
    set(${OUTPUT_DATA} "${_data}" PARENT_SCOPE)
    set(${OUTPUT_MASK} "${_masks}" PARENT_SCOPE)
    set(${OUTPUT_LENGTH} "${_length}" PARENT_SCOPE)
endfunction()

casioemu_mask_base64url("${CASIOEMU_ONLINE_BUILD_KEY_B64}"
    CASIOEMU_ONLINE_BUILD_KEY_MASKED_DATA
    CASIOEMU_ONLINE_BUILD_KEY_MASK_DATA
    CASIOEMU_ONLINE_BUILD_KEY_MASKED_LENGTH)
string(TIMESTAMP CASIOEMU_ONLINE_BUILD_TIMESTAMP "%Y%m%dT%H%M%SZ" UTC)
if(WIN32)
    set(CASIOEMU_ONLINE_BUILD_OS "Windows")
elseif(APPLE)
    set(CASIOEMU_ONLINE_BUILD_OS "macOS")
elseif(ANDROID)
    set(CASIOEMU_ONLINE_BUILD_OS "Android")
else()
    set(CASIOEMU_ONLINE_BUILD_OS "Linux")
endif()
if(CMAKE_SIZEOF_VOID_P EQUAL 8)
    set(CASIOEMU_ONLINE_BUILD_ARCH "x86_64")
else()
    set(CASIOEMU_ONLINE_BUILD_ARCH "x86")
endif()
if(ANDROID_ABI)
    set(CASIOEMU_ONLINE_BUILD_ARCH "${ANDROID_ABI}")
elseif(CMAKE_OSX_ARCHITECTURES MATCHES "arm64" AND CMAKE_OSX_ARCHITECTURES MATCHES "x86_64")
    set(CASIOEMU_ONLINE_BUILD_ARCH "universal")
elseif(CMAKE_OSX_ARCHITECTURES MATCHES "arm64")
    set(CASIOEMU_ONLINE_BUILD_ARCH "arm64")
endif()
set(ONLINE_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${ONLINE_GENERATED_DIR}")
execute_process(COMMAND git describe --tags --exact-match HEAD WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    OUTPUT_VARIABLE CASIOEMU_GIT_REF OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
if(NOT CASIOEMU_GIT_REF)
    execute_process(COMMAND git branch --show-current WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        OUTPUT_VARIABLE CASIOEMU_GIT_REF OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
endif()
execute_process(COMMAND git rev-parse --short HEAD WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    OUTPUT_VARIABLE CASIOEMU_GIT_COMMIT OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
execute_process(COMMAND git log -1 --format=%cd --date=format:%Y-%m-%d WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    OUTPUT_VARIABLE CASIOEMU_GIT_COMMIT_DATE OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
if(NOT CASIOEMU_GIT_REF)
    set(CASIOEMU_GIT_REF "detached")
endif()
string(REGEX REPLACE "[^A-Za-z0-9._-]" "_" CASIOEMU_GIT_REF "${CASIOEMU_GIT_REF}")
if(NOT CASIOEMU_GIT_COMMIT)
    set(CASIOEMU_GIT_COMMIT "0000000")
endif()
if(NOT CASIOEMU_GIT_COMMIT_DATE)
    set(CASIOEMU_GIT_COMMIT_DATE "1970-01-01")
endif()
configure_file(
    "${SOURCE_DIR}/StartupUi/OnlineBuildConfig.h.in"
    "${ONLINE_GENERATED_DIR}/OnlineBuildConfig.h"
    @ONLY
)
configure_file(
    "${SOURCE_DIR}/git_info.h.in"
    "${ONLINE_GENERATED_DIR}/git_info.h"
    @ONLY
)

set(ASMJIT_STATIC ON CACHE BOOL "Build AsmJit as a static library")
set(ASMJIT_BUILD_TEST OFF CACHE BOOL "Disable AsmJit tests")
set(ASMJIT_BUILD_EXAMPLES OFF CACHE BOOL "Disable AsmJit examples")

if(NOT CASIOEMU_WEB)
    message(STATUS "Attempting to add subdirectory: ${ASMJIT_DIR}")
    if(EXISTS "${ASMJIT_DIR}/CMakeLists.txt")
        message(STATUS "Found ${ASMJIT_DIR}/CMakeLists.txt")
        add_subdirectory(${ASMJIT_DIR})
        message(STATUS "Finished add_subdirectory(asmjit)")
    else()
        message(FATAL_ERROR "Could not find asmjit/CMakeLists.txt at ${ASMJIT_DIR}")
    endif()

    if(TARGET asmjit::asmjit)
        message(STATUS "Target asmjit::asmjit FOUND after add_subdirectory")
        if(APPLE)
            # AsmJit links the C runtime as the bare library "c".  On macOS the
            # compiler driver links it implicitly, and an explicit -lc can pick
            # up a stale /usr/local/lib/libc.a and break the link.
            get_target_property(ASMJIT_LINK_LIBRARIES asmjit INTERFACE_LINK_LIBRARIES)
            if(ASMJIT_LINK_LIBRARIES)
                list(REMOVE_ITEM ASMJIT_LINK_LIBRARIES "c")
                set_property(TARGET asmjit PROPERTY INTERFACE_LINK_LIBRARIES "${ASMJIT_LINK_LIBRARIES}")
            endif()
        endif()
    else()
        message(WARNING "Target asmjit::asmjit NOT FOUND after add_subdirectory")
    endif()
else()
    message(STATUS "Web build: skipping AsmJit; the browser target uses the interpreter")
endif()

# Sentry is optional: a fresh source checkout may not include the sentry-native
# submodule/overlay.  Auto-disable with a warning instead of failing configure
# with an obscure "add_subdirectory given source dir does not exist" error.
if(CASIOEMU_ENABLE_SENTRY AND NOT EXISTS "${CMAKE_SOURCE_DIR}/sentry-native/CMakeLists.txt")
    message(WARNING "CASIOEMU_ENABLE_SENTRY=ON but sentry-native/ is missing — disabling Sentry")
    set(CASIOEMU_ENABLE_SENTRY OFF CACHE BOOL "Build the bundled Sentry/Crashpad crash reporter" FORCE)
endif()

if(CASIOEMU_ENABLE_SENTRY AND NOT ANDROID AND NOT IOS AND NOT CASIOEMU_WEB)
    set(SENTRY_BUILD_SHARED_LIBS OFF CACHE BOOL "Disable Sentry shared lib" FORCE)
    set(SENTRY_BUILD_RUNTIMESTATIC ${BUILD_EXECUTABLE} CACHE BOOL "Static runtime for Sentry (MSVC /MT)" FORCE)
    set(SENTRY_BUILD_TESTS OFF CACHE BOOL "Disable Sentry tests" FORCE)
    set(SENTRY_BUILD_EXAMPLES OFF CACHE BOOL "Disable Sentry examples" FORCE)
    add_subdirectory(${CMAKE_SOURCE_DIR}/sentry-native sentry-native-build)
endif()

# Collect project include directories into a variable; will be applied to the target only (not globally)
set(PROJECT_INCLUDE_DIRS
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${SOURCE_DIR}
    ${SOURCE_DIR}/Chipset
    ${SOURCE_DIR}/Chipset/EPS6800Core
    ${SOURCE_DIR}/Containers
    ${SOURCE_DIR}/CrashHandler
    ${SOURCE_DIR}/Ext
    ${SOURCE_DIR}/Ext/cam
    ${SOURCE_DIR}/Gui
    ${SOURCE_DIR}/Gui/imgui
    ${SOURCE_DIR}/JitU8
    ${SOURCE_DIR}/Rop
    ${SOURCE_DIR}/Peripheral
    ${SOURCE_DIR}/Plugin
    ${SOURCE_DIR}/StartupUi
    ${SOURCE_DIR}/locales
    ${THIRD_PARTY_DIR}
    ${ASMJIT_DIR}/src
    ${MINIZ_DIR}
)

# PluginPackage.cpp uses Apple's CommonCrypto SHA-256 API.  On other targets
# supply a byte-identical streaming SHA-256 shim from the build tree.
if(NOT APPLE)
    list(APPEND PROJECT_INCLUDE_DIRS "${CMAKE_SOURCE_DIR}/cmake/compat-commoncrypto")
endif()

# find_library(SDL2 SDL2)

# find_library(SDL2_image SDL2_image)

# add_library(main SHARED)

# Search for all .cpp files in the CasioEmuMsvc directory 
# file(GLOB_RECURSE SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/*.cpp)

# Use individual directories instead of all to avoid asmjit's file testing
file(GLOB MAIN_SOURCES_ROOT "${SOURCE_DIR}/*.cpp")
file(GLOB MAIN_SOURCES_MINIZ "${MINIZ_DIR}/*.c")
file(GLOB MAIN_SOURCES_TINYXML2 "${TINYXML2_DIR}/*.cpp")
file(GLOB MAIN_SOURCES_CHIPSET CONFIGURE_DEPENDS "${SOURCE_DIR}/Chipset/*.cpp")
file(GLOB MAIN_SOURCES_EPS6800_CORE "${SOURCE_DIR}/Chipset/EPS6800Core/*.c")
file(GLOB MAIN_SOURCES_CRASH "${SOURCE_DIR}/CrashHandler/*.cpp")
file(GLOB MAIN_SOURCES_EXT "${SOURCE_DIR}/Ext/*.cpp" "${SOURCE_DIR}/Ext/*.mm")
# Objective-C++ sources are macOS-only; no cross toolchain here supports .mm.
if(NOT APPLE)
    list(FILTER MAIN_SOURCES_EXT EXCLUDE REGEX "\\.mm$")
endif()
file(GLOB MAIN_SOURCES_EXT_CAM "${SOURCE_DIR}/Ext/cam/*.cc")
file(GLOB MAIN_SOURCES_ROP "${SOURCE_DIR}/Rop/*.cpp")
file(GLOB MAIN_SOURCES_GUI "${SOURCE_DIR}/Gui/*.cpp")
file(GLOB MAIN_SOURCES_IMGUI "${SOURCE_DIR}/Gui/imgui/*.cpp")
file(GLOB MAIN_SOURCES_JIT "${SOURCE_DIR}/JitU8/*.cpp")
file(GLOB MAIN_SOURCES_PERIPHERAL CONFIGURE_DEPENDS "${SOURCE_DIR}/Peripheral/*.cpp")
file(GLOB MAIN_SOURCES_PLUGIN "${SOURCE_DIR}/Plugin/*.cpp")
file(GLOB MAIN_SOURCES_CTL CONFIGURE_DEPENDS "${SOURCE_DIR}/Ctl/*.cpp")
file(GLOB MAIN_SOURCES_SETTINGS CONFIGURE_DEPENDS "${SOURCE_DIR}/Settings/*.cpp")
file(GLOB MAIN_SOURCES_SHELL CONFIGURE_DEPENDS "${SOURCE_DIR}/Gui/Shell/*.cpp")
file(GLOB MAIN_SOURCES_TERMINAL CONFIGURE_DEPENDS "${SOURCE_DIR}/Terminal/*.cpp")
file(GLOB MAIN_SOURCES_STARTUP CONFIGURE_DEPENDS "${SOURCE_DIR}/StartupUi/*.cpp")
file(GLOB MAIN_SOURCES_WEB "${SOURCE_DIR}/Web/*.cpp")

if(CASIOEMU_WEB)
    list(FILTER MAIN_SOURCES_ROOT EXCLUDE REGEX "casioemu\\.cpp$")
    list(FILTER MAIN_SOURCES_EXT EXCLUDE REGEX "SysDialog\\.cpp$")
    list(FILTER MAIN_SOURCES_EXT EXCLUDE REGEX "DiscordRPC\\.cpp$")
    if(CASIOEMU_CORE_WEB)
        list(FILTER MAIN_SOURCES_WEB EXCLUDE REGEX "web_main\\.cpp$")
    else()
        list(FILTER MAIN_SOURCES_WEB EXCLUDE REGEX "core_api\\.cpp$")
    endif()
    set(MAIN_SOURCES
        ${MAIN_SOURCES_ROOT}
        ${MAIN_SOURCES_MINIZ}
        ${MAIN_SOURCES_TINYXML2}
        ${MAIN_SOURCES_CHIPSET}
        ${MAIN_SOURCES_EXT}
        ${MAIN_SOURCES_EXT_CAM}
        ${SOURCE_DIR}/Gui/Hooks.cpp
        ${SOURCE_DIR}/Ctl/CtlServer.cpp
        ${MAIN_SOURCES_PERIPHERAL}
        ${MAIN_SOURCES_WEB}
    )
    if(CASIOEMU_CORE_WEB)
        list(APPEND MAIN_SOURCES
            ${MAIN_SOURCES_IMGUI}
            ${SOURCE_DIR}/Gui/5800FileSystem.cpp
            ${SOURCE_DIR}/Gui/AddressWindow.cpp
            ${SOURCE_DIR}/Gui/BitmapViewer.cpp
            ${SOURCE_DIR}/Gui/CallAnalysis.cpp
            ${SOURCE_DIR}/Gui/CodeViewer.cpp
            ${SOURCE_DIR}/Gui/Editors.cpp
            ${SOURCE_DIR}/Gui/FileDialog.cpp
            ${SOURCE_DIR}/Gui/HwController.cpp
            ${SOURCE_DIR}/Gui/Injector.cpp
            ${SOURCE_DIR}/Gui/LabelViewer.cpp
            ${SOURCE_DIR}/Gui/MemBreakPoint.cpp
            ${SOURCE_DIR}/Gui/SnapshotWindow.cpp
            ${SOURCE_DIR}/Gui/Theme.cpp
            ${SOURCE_DIR}/Gui/ThemeManager.cpp
            ${SOURCE_DIR}/Gui/Ui.cpp
            ${SOURCE_DIR}/Gui/VariableWindow.cpp
            ${SOURCE_DIR}/Gui/WatchWindow.cpp
            ${SOURCE_DIR}/Gui/Localization.cpp
            ${MAIN_SOURCES_ROP}
            ${MAIN_SOURCES_SETTINGS}
        )
    endif()
else()
    set(MAIN_SOURCES
        ${MAIN_SOURCES_ROOT}
        ${MAIN_SOURCES_MINIZ}
        ${MAIN_SOURCES_TINYXML2}
        ${MAIN_SOURCES_CHIPSET}
        ${MAIN_SOURCES_CRASH}
        ${MAIN_SOURCES_EXT}
        ${MAIN_SOURCES_EXT_CAM}
        ${MAIN_SOURCES_GUI}
        ${MAIN_SOURCES_ROP}
        ${MAIN_SOURCES_IMGUI}
        ${MAIN_SOURCES_JIT}
        ${MAIN_SOURCES_PERIPHERAL}
        ${MAIN_SOURCES_PLUGIN}
        ${MAIN_SOURCES_CTL}
        ${MAIN_SOURCES_SETTINGS}
        ${MAIN_SOURCES_SHELL}
        ${MAIN_SOURCES_TERMINAL}
        ${MAIN_SOURCES_STARTUP}
    )
endif()

list(APPEND MAIN_SOURCES ${MAIN_SOURCES_EPS6800_CORE})

# target_sources(main PRIVATE ${MAIN_SOURCES})

if(BUILD_EXECUTABLE)
    message(STATUS "Building executable")
    if(CASIOEMU_CORE_WEB)
        set(TARGET_NAME "CasioEmuCore")
    elseif(CASIOEMU_WEB)
        set(TARGET_NAME "CasioEmuWeb")
    else()
        set(TARGET_NAME "CasioEmuMsvc")
    endif()
    
    if(WIN32)
        if(MSVC)
            set(WIN_RESOURCES ${CMAKE_CURRENT_SOURCE_DIR}/Resource.rc)
        else()
            # MinGW windres cannot parse the UTF-16LE Visual Studio .rc.
            # Convert a copy into the build tree and make resource.h / icons
            # visible to the resource compiler.
            set(WIN_RC_UTF8 "${CMAKE_CURRENT_BINARY_DIR}/Resource-utf8.rc")
            add_custom_command(
                OUTPUT "${WIN_RC_UTF8}"
                COMMAND ${CMAKE_COMMAND}
                    -DINPUT=${CMAKE_CURRENT_SOURCE_DIR}/Resource.rc
                    -DOUTPUT=${WIN_RC_UTF8}
                    -P ${CMAKE_SOURCE_DIR}/cmake/convert_rc_utf8.cmake
                DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/Resource.rc"
                COMMENT "Converting Resource.rc to UTF-8 for windres")
            set(WIN_RESOURCES "${WIN_RC_UTF8}")
            set(CMAKE_RC_FLAGS "${CMAKE_RC_FLAGS} -I${CMAKE_CURRENT_SOURCE_DIR}")
        endif()
    endif()

    if(APPLE)
        set(MAC_RESOURCES ${CMAKE_CURRENT_SOURCE_DIR}/icon.icns)
        set_source_files_properties(${MAC_RESOURCES} PROPERTIES MACOSX_PACKAGE_LOCATION "Resources")
        add_executable(${TARGET_NAME} MACOSX_BUNDLE ${MAIN_SOURCES} ${WIN_RESOURCES} ${MAC_RESOURCES})
        set_target_properties(${TARGET_NAME} PROPERTIES
            MACOSX_BUNDLE_INFO_STRING "Casio nX-U8/100 &amp; nX-U16/100 Emulator"
            MACOSX_BUNDLE_BUNDLE_NAME "CasioEmuMsvc"
            MACOSX_BUNDLE_IDENTIFIER "com.telecomadm1145.casioemumsvc"
            MACOSX_BUNDLE_GUI_IDENTIFIER "com.telecomadm1145.casioemumsvc"
            MACOSX_BUNDLE_BUNDLE_VERSION "1.1.0"
            MACOSX_BUNDLE_SHORT_VERSION_STRING "1.1.0"
            MACOSX_BUNDLE_COPYRIGHT "Copyright (C) 2024-2026 telecomadm1145"
            MACOSX_BUNDLE_ICON_FILE "icon.icns"
        )
    else()
        add_executable(${TARGET_NAME} ${MAIN_SOURCES} ${WIN_RESOURCES})
    endif()
else()
    message(STATUS "Building shared library")
    set(TARGET_NAME "main")
    add_library(${TARGET_NAME} SHARED ${MAIN_SOURCES})
endif()

# Script runtime: statically linked interpreter (patched vendored Lua).
target_link_libraries(${TARGET_NAME} PRIVATE lua)

# PlatformTags.h: "macos|linux|windows|android" x
#                 "x64|x32|arm64|arm64-android|any" as C string literals.
casioemu_apply_platform_tags(${TARGET_NAME})

if(CASIOEMU_CORE_WEB)
    find_package(Python3 COMPONENTS Interpreter)
    if(NOT Python3_Interpreter_FOUND)
        message(FATAL_ERROR "Python3 is required to build the web GUI font subset")
    endif()
    add_custom_command(
        OUTPUT "${GUI_FONT_SUBSET}"
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_CURRENT_SOURCE_DIR}/tools/build_gui_font_subset.py"
            "--project-root" "${CMAKE_CURRENT_SOURCE_DIR}"
            "--output" "${GUI_FONT_SUBSET}"
            "--python" "${Python3_EXECUTABLE}"
        DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/tools/build_gui_font_subset.py"
            ${GUI_FONT_LOCALE_SOURCES}
        COMMENT "Building bundled ImGui CJK fallback font subset"
        VERBATIM
    )
    add_custom_target(CasioEmuGuiFontSubset DEPENDS "${GUI_FONT_SUBSET}")
    add_dependencies(${TARGET_NAME} CasioEmuGuiFontSubset)
endif()

# Apply include dirs to target (scoped) to reduce global includes and compiler parsing
target_include_directories(${TARGET_NAME} PRIVATE ${PROJECT_INCLUDE_DIRS})
target_include_directories(${TARGET_NAME} BEFORE PRIVATE "${ONLINE_GENERATED_DIR}")

# Visible build stamp refreshed on every build (commit + local time).
set(BUILD_STAMP_CPP "${ONLINE_GENERATED_DIR}/build_stamp.cpp")
add_custom_target(build_stamp ALL
    COMMAND ${CMAKE_COMMAND}
        -DOUTPUT=${BUILD_STAMP_CPP}
        -DREPO=${CMAKE_SOURCE_DIR}
        -P ${CMAKE_SOURCE_DIR}/tools/gen_build_stamp.cmake
    BYPRODUCTS ${BUILD_STAMP_CPP}
    COMMENT "Refreshing build stamp")
target_sources(${TARGET_NAME} PRIVATE "${BUILD_STAMP_CPP}")
add_dependencies(${TARGET_NAME} build_stamp)

# ------------------------------------------------------------------ Theme presets
# Colour themes are data.  They are copied next to the executable (or into the
# bundle's Resources) so built-in presets and theme plugins share one loader.
set(THEMES_SOURCE_DIR "${CMAKE_SOURCE_DIR}/resources/themes")
if(EXISTS "${THEMES_SOURCE_DIR}")
    target_compile_definitions(${TARGET_NAME} PRIVATE
        CASIOEMU_THEMES_SOURCE_DIR="${THEMES_SOURCE_DIR}")
    if(APPLE AND BUILD_EXECUTABLE)
        add_custom_command(TARGET ${TARGET_NAME} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E make_directory
                "$<TARGET_BUNDLE_CONTENT_DIR:${TARGET_NAME}>/Resources/themes"
            COMMAND ${CMAKE_COMMAND} -E copy_directory
                "${THEMES_SOURCE_DIR}"
                "$<TARGET_BUNDLE_CONTENT_DIR:${TARGET_NAME}>/Resources/themes"
            COMMENT "Copying theme presets into the bundle")
    elseif(BUILD_EXECUTABLE)
        add_custom_command(TARGET ${TARGET_NAME} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E make_directory
                "$<TARGET_FILE_DIR:${TARGET_NAME}>/themes"
            COMMAND ${CMAKE_COMMAND} -E copy_directory
                "${THEMES_SOURCE_DIR}"
                "$<TARGET_FILE_DIR:${TARGET_NAME}>/themes"
            COMMENT "Copying theme presets next to the executable")
    endif()
else()
    message(STATUS "No resources/themes directory found; built-in presets will fall back to the legacy style")
endif()

if(CASIOEMU_BUILD_SETTINGS_TESTS AND NOT CASIOEMU_WEB AND BUILD_EXECUTABLE)
    add_executable(casioemu_settings_smoke
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/settings_smoke.cpp"
        "${SOURCE_DIR}/Settings/Settings.cpp")
    target_include_directories(casioemu_settings_smoke PRIVATE
        "${SOURCE_DIR}"
        "${THIRD_PARTY_DIR}")
    target_compile_definitions(casioemu_settings_smoke PRIVATE
        CASIOEMU_THEMES_SOURCE_DIR="${THEMES_SOURCE_DIR}")
    set_target_properties(casioemu_settings_smoke PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
    # The target existed but was never registered, so ctest could never run it
    # even when explicitly enabled with CASIOEMU_BUILD_SETTINGS_TESTS=ON.
    add_test(NAME settings_smoke COMMAND casioemu_settings_smoke)
    set_tests_properties(settings_smoke PROPERTIES TIMEOUT 120)
endif()

# ------------------------------------------------ eps6800 adapter self-check
# tests/eps6800_adapter_smoke.cpp had no CMake target and no add_test(), so it
# was dead code from the test harness' point of view.  It links ePSCpu.cpp plus
# the vendored EPS6800Core/*.c sources and, with no ROM argument, runs only the
# deterministic synthetic checks (no hardware/ROM required) — safe for CTest.
# Gated off by default; enable with -DCASIOEMU_BUILD_EPS6800_TESTS=ON.
if(CASIOEMU_BUILD_EPS6800_TESTS AND NOT CASIOEMU_WEB AND BUILD_EXECUTABLE)
    add_executable(casioemu_eps6800_adapter_smoke
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/eps6800_adapter_smoke.cpp"
        "${SOURCE_DIR}/Chipset/ePSCpu.cpp"
        ${MAIN_SOURCES_EPS6800_CORE})
    target_include_directories(casioemu_eps6800_adapter_smoke PRIVATE
        "${SOURCE_DIR}"
        "${SOURCE_DIR}/Chipset"
        "${SOURCE_DIR}/Chipset/EPS6800Core"
        "${THIRD_PARTY_DIR}")
    set_target_properties(casioemu_eps6800_adapter_smoke PROPERTIES
        CXX_STANDARD 20
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
    add_test(NAME eps6800_adapter_smoke COMMAND casioemu_eps6800_adapter_smoke)
    set_tests_properties(eps6800_adapter_smoke PROPERTIES TIMEOUT 120)
endif()

# --------------------------------------------------- screen worker lifetime test
# Starts/stops the LCD worker repeatedly, then exits while it is still running
# and taking the process-wide settings lease. Exercises the shutdown/destruction
# order that used to abort in std::recursive_mutex::lock() at process exit.
if(NOT CASIOEMU_WEB AND BUILD_EXECUTABLE)
    find_package(Threads REQUIRED)
    add_executable(casioemu_screen_thread_lifetime
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/screen_thread_lifetime.cpp"
        "${SOURCE_DIR}/Peripheral/OrdinaryLcdHistory.cpp")
    target_include_directories(casioemu_screen_thread_lifetime PRIVATE
        "${SOURCE_DIR}"
        "${SOURCE_DIR}/Peripheral"
        "${THIRD_PARTY_DIR}")
    target_link_libraries(casioemu_screen_thread_lifetime PRIVATE
        SDL2::SDL2
        Threads::Threads)
    set_target_properties(casioemu_screen_thread_lifetime PROPERTIES
        CXX_STANDARD 20
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
    add_test(NAME screen_thread_lifetime COMMAND casioemu_screen_thread_lifetime)
    set_tests_properties(screen_thread_lifetime PROPERTIES TIMEOUT 120)
endif()

# ------------------------------------------------------------------ plugin tests
# plugin_loader_smoke: deterministic, GUI-free coverage for manifest parsing,
# permission mapping/denial, zip traversal/case/limit hardening, trust history,
# payload/layout documents and the fPluginUnload path.
# plugin_registry_headless: end-to-end registry harness with a fake host; loads
# theme/inject/layout/tool fixtures, asserts states, permission denials, hash-
# change re-prompts, unload, install and theme token application.
if(CASIOEMU_PLUGIN_TESTS AND NOT CASIOEMU_WEB AND BUILD_EXECUTABLE)
    enable_testing()
    find_package(Threads REQUIRED)

    add_library(casioemu_plugin_unload_fixture MODULE
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/plugin_unload_fixture.cpp")
    target_include_directories(casioemu_plugin_unload_fixture PRIVATE
        "${SOURCE_DIR}"
        "${SOURCE_DIR}/Plugin")
    target_compile_definitions(casioemu_plugin_unload_fixture PRIVATE
        PLUGIN_FIXTURE_NO_ABI)
    set_target_properties(casioemu_plugin_unload_fixture PROPERTIES
        PREFIX ""
        OUTPUT_NAME "plugin_unload_fixture"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")

    add_library(casioemu_plugin_window_fixture MODULE
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/plugin_unload_fixture.cpp")
    target_include_directories(casioemu_plugin_window_fixture PRIVATE
        "${SOURCE_DIR}"
        "${SOURCE_DIR}/Plugin"
        "${SOURCE_DIR}/Gui/imgui")
    target_compile_definitions(casioemu_plugin_window_fixture PRIVATE
        PLUGIN_FIXTURE_WINDOW)
    if(APPLE)
        target_link_options(casioemu_plugin_window_fixture PRIVATE "-undefined" "dynamic_lookup")
    endif()
    set_target_properties(casioemu_plugin_window_fixture PROPERTIES
        PREFIX ""
        OUTPUT_NAME "plugin_window_fixture"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")

    foreach(plugin_fixture_variant badapi badabi)
        string(TOUPPER "${plugin_fixture_variant}" plugin_fixture_upper)
        add_library(casioemu_plugin_${plugin_fixture_variant}_fixture MODULE
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/plugin_unload_fixture.cpp")
        target_include_directories(casioemu_plugin_${plugin_fixture_variant}_fixture PRIVATE
            "${SOURCE_DIR}"
            "${SOURCE_DIR}/Plugin"
            "${SOURCE_DIR}/Gui/imgui")
        target_compile_definitions(casioemu_plugin_${plugin_fixture_variant}_fixture PRIVATE
            PLUGIN_FIXTURE_WINDOW
            PLUGIN_FIXTURE_${plugin_fixture_upper})
        if(APPLE)
            target_link_options(casioemu_plugin_${plugin_fixture_variant}_fixture PRIVATE
                "-undefined" "dynamic_lookup")
        endif()
        set_target_properties(casioemu_plugin_${plugin_fixture_variant}_fixture PROPERTIES
            PREFIX ""
            OUTPUT_NAME "plugin_${plugin_fixture_variant}_fixture"
            LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
    endforeach()

    set(PLUGIN_TEST_COMMON_SOURCES
        "${SOURCE_DIR}/Plugin/PluginManifest.cpp"
        "${SOURCE_DIR}/Plugin/PluginPackage.cpp"
        "${SOURCE_DIR}/Plugin/PluginTrust.cpp"
        "${SOURCE_DIR}/Plugin/PluginPayloads.cpp"
        "${SOURCE_DIR}/Plugin/PluginLayout.cpp"
        "${SOURCE_DIR}/Plugin/PluginPermissions.cpp"
        "${SOURCE_DIR}/Plugin/PluginResources.cpp"
        "${SOURCE_DIR}/Plugin/PluginNative.cpp"
        "${MINIZ_DIR}/miniz.c"
        "${MINIZ_DIR}/miniz_zip.c"
        "${MINIZ_DIR}/miniz_tdef.c"
        "${MINIZ_DIR}/miniz_tinfl.c")

    add_executable(casioemu_plugin_loader_smoke
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/plugin_loader_smoke.cpp"
        ${PLUGIN_TEST_COMMON_SOURCES})
    target_include_directories(casioemu_plugin_loader_smoke PRIVATE
        "${SOURCE_DIR}"
        "${SOURCE_DIR}/Plugin"
        "${THIRD_PARTY_DIR}"
        "${MINIZ_DIR}")
    set_target_properties(casioemu_plugin_loader_smoke PROPERTIES
        C_STANDARD 11
        CXX_STANDARD 20
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
    target_compile_definitions(casioemu_plugin_loader_smoke PRIVATE
        CASIOEMU_TEST_FIXTURE_PATH="$<TARGET_FILE:casioemu_plugin_unload_fixture>")
    add_dependencies(casioemu_plugin_loader_smoke casioemu_plugin_unload_fixture)
    add_test(NAME plugin_loader_smoke COMMAND casioemu_plugin_loader_smoke)
    if(TEST plugin_loader_smoke)
        set_tests_properties(plugin_loader_smoke PROPERTIES
            ENVIRONMENT "CASIOEMU_PLUGIN_TEST_ROOT=/Users/kin/Desktop/Wiz/temp/plugin-tests")
    endif()

    add_executable(casioemu_plugin_registry_headless
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/plugin_registry_headless.cpp"
        "${SOURCE_DIR}/Plugin/ScriptRuntime.cpp"
        "${SOURCE_DIR}/Plugin/PluginRegistry.cpp"
        "${SOURCE_DIR}/Plugin/PluginHost.cpp"
        "${SOURCE_DIR}/Plugin/PluginHostApi.cpp"
        "${SOURCE_DIR}/Plugin/ThemeTokens.cpp"
        "${SOURCE_DIR}/Gui/imgui/imgui.cpp"
        "${SOURCE_DIR}/Gui/imgui/imgui_draw.cpp"
        "${SOURCE_DIR}/Gui/imgui/imgui_tables.cpp"
        "${SOURCE_DIR}/Gui/imgui/imgui_widgets.cpp"
        ${PLUGIN_TEST_COMMON_SOURCES})
    target_include_directories(casioemu_plugin_registry_headless PRIVATE
        "${SOURCE_DIR}"
        "${SOURCE_DIR}/Plugin"
        "${SOURCE_DIR}/Gui/imgui"
        "${THIRD_PARTY_DIR}"
        "${MINIZ_DIR}")
    set_target_properties(casioemu_plugin_registry_headless PROPERTIES
        C_STANDARD 11
        CXX_STANDARD 20
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
    target_compile_definitions(casioemu_plugin_registry_headless PRIVATE
        CASIOEMU_PLUGIN_WINDOW_FIXTURE="$<TARGET_FILE:casioemu_plugin_window_fixture>"
        CASIOEMU_PLUGIN_BAD_API_FIXTURE="$<TARGET_FILE:casioemu_plugin_badapi_fixture>"
        CASIOEMU_PLUGIN_BAD_ABI_FIXTURE="$<TARGET_FILE:casioemu_plugin_badabi_fixture>")
    if(APPLE)
        target_link_options(casioemu_plugin_registry_headless PRIVATE "-Wl,-export_dynamic")
    elseif(UNIX)
        # ELF dlopen() fixtures resolve ImGui/host symbols from this executable;
        # without -rdynamic they fail to load and 14 registry checks fail.
        target_link_options(casioemu_plugin_registry_headless PRIVATE "-rdynamic")
    endif()
    target_link_libraries(casioemu_plugin_registry_headless PRIVATE Threads::Threads lua)
    add_dependencies(casioemu_plugin_registry_headless
        casioemu_plugin_window_fixture
        casioemu_plugin_badapi_fixture
        casioemu_plugin_badabi_fixture)
    add_test(NAME plugin_registry_headless COMMAND casioemu_plugin_registry_headless)
    if(TEST plugin_registry_headless)
        set_tests_properties(plugin_registry_headless PROPERTIES
            ENVIRONMENT "CASIOEMU_PLUGIN_TEST_ROOT=/Users/kin/Desktop/Wiz/temp/plugin-tests")
    endif()

    # Sandbox-escape regressions: budget-exhaustion __close bypass and the
    # global load() binary-bytecode escape.  The TIMEOUT is a safety net: a
    # regression of the __close bug hangs instead of returning a budget error.
    add_executable(casioemu_script_runtime_security
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/script_runtime_security.cpp"
        "${SOURCE_DIR}/Plugin/ScriptRuntime.cpp")
    target_include_directories(casioemu_script_runtime_security PRIVATE
        "${SOURCE_DIR}"
        "${SOURCE_DIR}/Plugin")
    # Enables the test-only TestCallMutex() seam used by the cross-thread
    # lua_State serialization regression.  Production builds never define it.
    target_compile_definitions(casioemu_script_runtime_security PRIVATE CASIOEMU_SCRIPT_RUNTIME_TEST)
    set_target_properties(casioemu_script_runtime_security PROPERTIES
        CXX_STANDARD 20
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
    target_link_libraries(casioemu_script_runtime_security PRIVATE lua)
    add_test(NAME script_runtime_security COMMAND casioemu_script_runtime_security)
    set_tests_properties(script_runtime_security PROPERTIES TIMEOUT 30)

    # RomPackage::Read() fail-closed regressions (V_PKG2): truncation, CRC,
    # version validation and hostile size prefixes.
    add_executable(casioemu_rom_package_security
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/rom_package_security.cpp")
    target_include_directories(casioemu_rom_package_security PRIVATE "${SOURCE_DIR}")
    set_target_properties(casioemu_rom_package_security PROPERTIES
        CXX_STANDARD 20
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
    add_test(NAME rom_package_security COMMAND casioemu_rom_package_security)
endif()

# ------------------------------------------------- FA05 architecture dispatch
# Host-only, SDL-free regressions for the data-driven architecture descriptor:
#   arch_descriptor_smoke - descriptor parsing/defaults/config round-trip
#   arch_dispatch_probe   - before/after provider selection for CG50/GIII/CG100
if(NOT CASIOEMU_WEB AND BUILD_EXECUTABLE)
    foreach(fa05_test arch_descriptor_smoke arch_dispatch_probe)
        add_executable(casioemu_${fa05_test}
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/${fa05_test}.cpp")
        target_include_directories(casioemu_${fa05_test} PRIVATE "${SOURCE_DIR}")
        set_target_properties(casioemu_${fa05_test} PROPERTIES
            CXX_STANDARD 20
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
        add_test(NAME ${fa05_test} COMMAND casioemu_${fa05_test})
        set_tests_properties(${fa05_test} PROPERTIES TIMEOUT 30)
    endforeach()
endif()


# ------------------------------------------------------------------ Wiz toolchain
# The Wiz / CWiz compiler, built in-process (see third_party/wiz). The Toolchain
# and Calculator debugger windows use it to compile a program and load the image
# into the running model.
option(CASIOEMU_WIZ_TOOLCHAIN "Build the bundled Wiz/CWiz toolchain into the GUI" ON)
if(CASIOEMU_WIZ_TOOLCHAIN AND NOT CASIOEMU_WEB)
    set(WIZ_TOOLCHAIN_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/wiz")
    if(EXISTS "${WIZ_TOOLCHAIN_DIR}/CMakeLists.txt")
        message(STATUS "Building the bundled Wiz/CWiz toolchain")
        add_subdirectory("${WIZ_TOOLCHAIN_DIR}" wiz-toolchain)
        target_link_libraries(${TARGET_NAME} PRIVATE wizcore)
        target_compile_definitions(${TARGET_NAME} PRIVATE CASIOEMU_WIZ_TOOLCHAIN)
        target_compile_definitions(${TARGET_NAME} PRIVATE
            CASIOEMU_WIZ_DATA_DIR="${WIZ_TOOLCHAIN_DIR}/data")
        # The example library: prefer the checkout's examples/ directory so a
        # rebuild always ships the current library; fall back to the vendored
        # copy for the standalone repository.
        # The current Wiz checkout lives beside the emulator repository.
        # Prefer it so newly added RAC/CWiz counterparts are shipped; the
        # vendored copy remains the standalone fallback.
        set(WIZ_EXAMPLES_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../Wiz/examples")
        if(NOT IS_DIRECTORY "${WIZ_EXAMPLES_DIR}")
            set(WIZ_EXAMPLES_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../examples")
        endif()
        if(NOT IS_DIRECTORY "${WIZ_EXAMPLES_DIR}")
            set(WIZ_EXAMPLES_DIR "${WIZ_TOOLCHAIN_DIR}/examples")
        endif()
        if(IS_DIRECTORY "${WIZ_EXAMPLES_DIR}")
            message(STATUS "Wiz examples: ${WIZ_EXAMPLES_DIR}")
            target_compile_definitions(${TARGET_NAME} PRIVATE
                CASIOEMU_WIZ_EXAMPLES_DIR="${WIZ_EXAMPLES_DIR}")
        else()
            message(WARNING "No Wiz example library found; the app will not show examples")
        endif()
        if(APPLE AND BUILD_EXECUTABLE)
            # Ship the complete Wiz data and example library inside the bundle.
            # Keep the standalone repository self-contained: examples live next
            # to the embedded toolchain and are copied into the app bundle.
            if(IS_DIRECTORY "${WIZ_EXAMPLES_DIR}")
                add_custom_command(TARGET ${TARGET_NAME} POST_BUILD
                    COMMAND ${CMAKE_COMMAND} -E rm -rf
                        "$<TARGET_BUNDLE_CONTENT_DIR:${TARGET_NAME}>/Resources/wiz/examples"
                    COMMAND ${CMAKE_COMMAND} -E copy_directory
                        "${WIZ_TOOLCHAIN_DIR}/data"
                        "$<TARGET_BUNDLE_CONTENT_DIR:${TARGET_NAME}>/Resources/wiz"
                    COMMAND ${CMAKE_COMMAND} -E copy_directory
                        "${WIZ_EXAMPLES_DIR}"
                        "$<TARGET_BUNDLE_CONTENT_DIR:${TARGET_NAME}>/Resources/wiz/examples"
                    COMMENT "Copying the Wiz toolchain data and examples into the bundle")
            endif()
            # ROP builds invoke RAC as a separate GPL-3.0 process. Include the
            # checkout in desktop bundles so Finder-launched builds do not
            # depend on the user's working directory or shell environment.
            set(WIZ_RAC_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/../../../Wiz/tools/rac-compiler")
            if(NOT IS_DIRECTORY "${WIZ_RAC_SOURCE}")
                set(WIZ_RAC_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/../../Wiz/tools/rac-compiler")
            endif()
            if(IS_DIRECTORY "${WIZ_RAC_SOURCE}")
                add_custom_command(TARGET ${TARGET_NAME} POST_BUILD
                    COMMAND ${CMAKE_COMMAND} -E rm -rf
                        "$<TARGET_BUNDLE_CONTENT_DIR:${TARGET_NAME}>/Resources/wiz/tools/rac-compiler"
                    COMMAND ${CMAKE_COMMAND} -E copy_directory
                        "${WIZ_RAC_SOURCE}"
                        "$<TARGET_BUNDLE_CONTENT_DIR:${TARGET_NAME}>/Resources/wiz/tools/rac-compiler"
                    COMMENT "Copying RAC compiler into the Wiz bundle")
            else()
                message(WARNING "RAC checkout not found; ROP builds will require RAC_COMPILER")
            endif()
            # The models are read from "./models" next to the executable, so the
            # bundle needs them.  Replace the directory instead of merging into
            # it: a leftover "fx-580VN X 1" folder crashes the model loader.
            if(IS_DIRECTORY "${CMAKE_SOURCE_DIR}/models")
                add_custom_command(TARGET ${TARGET_NAME} POST_BUILD
                    COMMAND ${CMAKE_COMMAND} -E rm -rf
                        "$<TARGET_BUNDLE_CONTENT_DIR:${TARGET_NAME}>/MacOS/models"
                    COMMAND ${CMAKE_COMMAND} -E copy_directory
                        "${CMAKE_SOURCE_DIR}/models"
                        "$<TARGET_BUNDLE_CONTENT_DIR:${TARGET_NAME}>/MacOS/models"
                    COMMENT "Copying the models into the bundle")
            endif()
            set(WIZ_DOCS_SOURCE "/Users/kin/Desktop/Wiz/docs")
            if(NOT IS_DIRECTORY "${WIZ_DOCS_SOURCE}")
                set(WIZ_DOCS_SOURCE "${CMAKE_SOURCE_DIR}/../Wiz/docs")
            endif()
            add_custom_command(TARGET ${TARGET_NAME} POST_BUILD
                COMMAND ${CMAKE_COMMAND}
                    -DDEST=$<TARGET_BUNDLE_CONTENT_DIR:${TARGET_NAME}>/Resources/docs
                    -DEMU_DOCS=${CMAKE_SOURCE_DIR}/docs
                    -DEMU_ROOT=${CMAKE_SOURCE_DIR}
                    -DWIZ_DOCS=${WIZ_DOCS_SOURCE}
                    -P ${CMAKE_SOURCE_DIR}/tools/copy_bundle_docs.cmake
                COMMENT "Copying documentation into the bundle")
        endif()
    else()
        message(STATUS "Wiz toolchain sources are missing; building without them")
    endif()
endif()

if(NOT CASIOEMU_WEB)
    FetchContent_Declare(monocypher
        GIT_REPOSITORY https://github.com/LoupVaillant/Monocypher.git
        GIT_TAG ab2b16dd619ad5f6979a4fbe69cfa324a6fcc35f
    )
    FetchContent_MakeAvailable(monocypher)
    target_sources(${TARGET_NAME} PRIVATE
        "${monocypher_SOURCE_DIR}/src/monocypher.c"
        "${monocypher_SOURCE_DIR}/src/optional/monocypher-ed25519.c"
    )
    target_include_directories(${TARGET_NAME} PRIVATE
        "${monocypher_SOURCE_DIR}/src"
        "${monocypher_SOURCE_DIR}/src/optional"
    )
endif()

if(CASIOEMU_WEB)
    target_compile_definitions(${TARGET_NAME} PRIVATE DISABLE_SENTRY ASMJIT_NO_JIT CASIOEMU_WEB)
else()
    target_compile_definitions(${TARGET_NAME} PRIVATE ASMJIT_STATIC)
endif()

if(NOT CASIOEMU_ENABLE_SENTRY)
    # The Sentry runtime is not built, so the crash reporter has to be
    # compiled out as well (Config.hpp keys off DISABLE_SENTRY).
    target_compile_definitions(${TARGET_NAME} PRIVATE DISABLE_SENTRY)
endif()

if(WIN32)
    #target_link_options(${TARGET_NAME} PRIVATE "-mconsole")
    if(NOT MSVC)
        target_link_options(${TARGET_NAME} PRIVATE
            "-static-libgcc"
            "-static-libstdc++"
            "-static"
        )
        # MinGW-w64 has no POSIX setenv()/dlfcn API.  Inject the setenv shim
        # and a compat include dir rather than editing source files owned by
        # other work streams.
        target_compile_options(${TARGET_NAME} PRIVATE
            -include "${CMAKE_SOURCE_DIR}/cmake/win32-compat.h")
        target_include_directories(${TARGET_NAME} BEFORE PRIVATE
            "${CMAKE_SOURCE_DIR}/cmake/compat-win")
    endif()
    target_compile_definitions(${TARGET_NAME} PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()

if(MSVC)
    # Ensure UTF-8 and increase compiler heap and object limits for large translation units
    target_compile_options(${TARGET_NAME} PRIVATE /utf-8 /Zm200 /bigobj)
endif()

if(CASIOEMU_WEB)
    target_compile_options(${TARGET_NAME} PRIVATE
        -fexceptions
        -sUSE_SDL=2
        -sUSE_SDL_IMAGE=2
    )
    if(CASIOEMU_CORE_WEB)
        target_compile_options(${TARGET_NAME} PRIVATE
            -pthread
        )
        target_compile_definitions(${TARGET_NAME} PRIVATE CASIOEMU_CORE_WEB CASIOEMU_DISABLE_RAM_IMAGE CASIOEMU_ENABLE_KEYBOARD_KI_WRITE)
        target_link_options(${TARGET_NAME} PRIVATE
            -pthread
            -fexceptions
            -sDISABLE_EXCEPTION_CATCHING=0
            -sUSE_PTHREADS=1
            -sPTHREAD_POOL_SIZE=4
            -sDEFAULT_PTHREAD_STACK_SIZE=8388608
            -sUSE_SDL=2
            -sUSE_SDL_IMAGE=2
            "SHELL:-sSDL2_IMAGE_FORMATS=[\"png\"]"
            -sALLOW_MEMORY_GROWTH=1
            -sINITIAL_MEMORY=134217728
            -sSTACK_SIZE=8388608
            -sEXIT_RUNTIME=0
            -sFORCE_FILESYSTEM=1
            -sMODULARIZE=1
            -sEXPORT_NAME=CasioEmuCoreModule
            "SHELL:-sEXPORTED_RUNTIME_METHODS=['FS','IDBFS','ccall','cwrap','HEAPU8']"
            "SHELL:-sEXPORTED_FUNCTIONS=['_main','_malloc','_free','_casioemu_core_set_status_indicators','_casioemu_core_set_eps_config','_casioemu_core_set_model_id','_casioemu_core_init_real_rom','_casioemu_core_init_real_rom_with_flash','_casioemu_core_init_sim_rom','_casioemu_core_shutdown','_casioemu_core_start','_casioemu_core_stop','_casioemu_core_reset','_casioemu_core_is_running','_casioemu_core_cpu_time','_casioemu_core_qr_update','_casioemu_core_qr_active','_casioemu_core_qr_version','_casioemu_core_qr_revision','_casioemu_core_qr_data','_casioemu_core_button_event','_casioemu_core_sdl_key_event','_casioemu_core_bind_sdl_key','_casioemu_core_set_display_color','_casioemu_core_set_screen_shadow','_casioemu_core_update_frame','_casioemu_core_frame_ptr','_casioemu_core_frame_width','_casioemu_core_frame_height','_casioemu_core_status_alpha_ptr','_casioemu_core_status_alpha_len','_casioemu_core_set_solar_voltage','_casioemu_core_set_battery_voltage','_casioemu_core_persistent_ram_size','_casioemu_core_save_persistent_ram','_casioemu_core_load_persistent_ram','_casioemu_core_snapshot_ptr','_casioemu_core_snapshot_len','_casioemu_core_save_snapshot','_casioemu_core_load_snapshot','_casioemu_core_rom_version','_casioemu_core_gui_supported','_casioemu_core_gui_attach','_casioemu_core_gui_detach','_casioemu_core_gui_is_attached','_casioemu_core_gui_frame','_casioemu_core_gui_frame_ptr','_casioemu_core_gui_frame_len','_casioemu_core_gui_width','_casioemu_core_gui_height','_casioemu_core_gui_set_locale','_casioemu_core_gui_pointer','_casioemu_core_gui_wheel','_casioemu_core_gui_key','_casioemu_core_gui_text','_casioemu_core_gui_want_text_input','_casioemu_core_gui_ime_visible','_casioemu_core_gui_ime_x','_casioemu_core_gui_ime_y','_casioemu_core_gui_ime_line_height','_casioemu_core_gui_set_clipboard_text','_casioemu_core_gui_clipboard_write_pending','_casioemu_core_gui_clipboard_write_text','_casioemu_core_gui_clipboard_write_revision','_casioemu_core_gui_clipboard_write_ack','_casioemu_core_gui_file_request_pending','_casioemu_core_gui_file_request_kind','_casioemu_core_gui_file_request_path','_casioemu_core_gui_file_request_name','_casioemu_core_gui_file_request_ack','_casioemu_core_gui_file_request_complete']"
            "SHELL:--preload-file ${CMAKE_CURRENT_SOURCE_DIR}/locales@/locales"
            "SHELL:--preload-file ${GUI_FONT_SUBSET}@/fonts/CasioEmuGuiCJKSubset.otf"
            "SHELL:--preload-file ${CMAKE_CURRENT_SOURCE_DIR}/roms.db@/roms.db"
            -lidbfs.js
        )
        if(CASIOEMU_WEB_DEBUG_INFO)
            target_compile_options(${TARGET_NAME} PRIVATE
                -gsource-map
                -fno-omit-frame-pointer
            )
            target_link_options(${TARGET_NAME} PRIVATE
                -gsource-map
                --profiling-funcs
                -sASSERTIONS=2
                -sSAFE_HEAP=1
                -sSTACK_OVERFLOW_CHECK=2
            )
        endif()
        set_target_properties(${TARGET_NAME} PROPERTIES SUFFIX ".js")
    else()
        target_link_options(${TARGET_NAME} PRIVATE
            -fexceptions
            -sDISABLE_EXCEPTION_CATCHING=0
            -sUSE_SDL=2
            -sUSE_SDL_IMAGE=2
            "SHELL:-sSDL2_IMAGE_FORMATS=[\"png\",\"svg\"]"
            -sALLOW_MEMORY_GROWTH=1
            -sINITIAL_MEMORY=134217728
            -sEXIT_RUNTIME=0
            -sFORCE_FILESYSTEM=1
            "SHELL:-sEXPORTED_RUNTIME_METHODS=['FS','IDBFS','ccall','cwrap','UTF8ToString']"
            "SHELL:-sEXPORTED_FUNCTIONS=['_main','_casioemu_web_start','_casioemu_web_stop','_casioemu_web_pause','_casioemu_web_reset','_casioemu_web_resize','_casioemu_web_syncfs','_casioemu_web_set_zoom']"
            --shell-file
            "${CMAKE_CURRENT_SOURCE_DIR}/web/shell.html"
            "SHELL:--preload-file ${CMAKE_CURRENT_SOURCE_DIR}/locales@/locales"
            "SHELL:--preload-file ${CMAKE_CURRENT_SOURCE_DIR}/roms.db@/roms.db"
            -lidbfs.js
        )
        set_target_properties(${TARGET_NAME} PROPERTIES SUFFIX ".html")
    endif()
elseif(BUILD_EXECUTABLE)
    target_link_libraries(${TARGET_NAME} PRIVATE
        SDL2::SDL2
        SDL2_image::SDL2_image-static
        #CpuFeatures::cpu_features
        asmjit::asmjit
    )
    find_package(CURL QUIET)
    if(NOT CURL_FOUND)
        include(FetchContent)
        set(BUILD_CURL_EXE OFF CACHE BOOL "" FORCE)
        set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
        set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
        set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
        if(WIN32)
            set(CURL_USE_SCHANNEL ON CACHE BOOL "" FORCE)
        endif()
        set(CURL_USE_LIBPSL OFF CACHE BOOL "" FORCE)
        set(CURL_USE_LIBSSH2 OFF CACHE BOOL "" FORCE)
        set(CURL_ZLIB OFF CACHE STRING "" FORCE)
        set(CURL_DISABLE_LDAP ON CACHE BOOL "" FORCE)
        set(CURL_DISABLE_LDAPS ON CACHE BOOL "" FORCE)
        FetchContent_Declare(curl
            GIT_REPOSITORY https://github.com/curl/curl.git
            GIT_TAG curl-8_11_1
            GIT_SHALLOW TRUE
        )
        FetchContent_MakeAvailable(curl)
    endif()
    target_link_libraries(${TARGET_NAME} PRIVATE CURL::libcurl)
    if(WIN32)
        target_link_libraries(${TARGET_NAME} PRIVATE
            SDL2::SDL2main
            winmm
            dwmapi
            dbghelp
            imm32
            crypt32
            bcrypt
            ws2_32
        )
        set_target_properties(${TARGET_NAME} PROPERTIES PREFIX "")
    elseif(APPLE)
        find_library(APPKIT_FRAMEWORK AppKit)
        find_library(SECURITY_FRAMEWORK Security REQUIRED)
        target_link_libraries(${TARGET_NAME} PRIVATE
            -lpthread
            -ldl
            -lm
            ${APPKIT_FRAMEWORK}
            ${SECURITY_FRAMEWORK}
        )
    else()
        find_package(PkgConfig QUIET)
        if(PkgConfig_FOUND)
            pkg_check_modules(LIBSECRET QUIET IMPORTED_TARGET libsecret-1)
            if(LIBSECRET_FOUND)
                target_link_libraries(${TARGET_NAME} PRIVATE PkgConfig::LIBSECRET)
                target_compile_definitions(${TARGET_NAME} PRIVATE CASIOEMU_HAS_LIBSECRET=1)
            endif()
        endif()
        target_link_libraries(${TARGET_NAME} PRIVATE
            -Wl,--start-group
            -lpthread
            -ldl
            -lrt
            -lm
            -Wl,--end-group
        )
    endif()
else()
    target_link_libraries(${TARGET_NAME} PRIVATE
        SDL2::SDL2
        SDL2_image::SDL2_image
        #CpuFeatures::cpu_features
        asmjit::asmjit
    )
    if(ANDROID)
        target_link_libraries(${TARGET_NAME} PRIVATE log mediandk)
    endif()
endif()

if(CASIOEMU_ENABLE_SENTRY AND NOT ANDROID AND NOT IOS AND NOT CASIOEMU_WEB)
    target_include_directories(${TARGET_NAME} PRIVATE ${CMAKE_SOURCE_DIR}/discord-rpc/include)
    target_link_libraries(${TARGET_NAME} PRIVATE discord-rpc sentry::sentry "-framework Cocoa")
elseif(NOT ANDROID AND NOT IOS AND NOT CASIOEMU_WEB)
    target_include_directories(${TARGET_NAME} PRIVATE ${CMAKE_SOURCE_DIR}/discord-rpc/include)
    target_link_libraries(${TARGET_NAME} PRIVATE discord-rpc)
endif()

file(GLOB LOCALE_FILES "${CMAKE_CURRENT_SOURCE_DIR}/locales/*.lc")

if(ANDROID)
    add_custom_command(TARGET ${TARGET_NAME} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_SOURCE_DIR}/app/src/main/assets/locales)
    foreach(FILE_PATH ${LOCALE_FILES})
        add_custom_command(TARGET ${TARGET_NAME} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${FILE_PATH}
            ${CMAKE_SOURCE_DIR}/app/src/main/assets/locales/)
    endforeach()
    add_custom_command(TARGET ${TARGET_NAME} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
        ${CMAKE_CURRENT_SOURCE_DIR}/roms.db
        ${CMAKE_SOURCE_DIR}/app/src/main/assets/roms.db || ${CMAKE_COMMAND} -E true)
elseif(BUILD_EXECUTABLE AND NOT CASIOEMU_WEB)
    add_custom_command(TARGET ${TARGET_NAME} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory $<TARGET_FILE_DIR:${TARGET_NAME}>/locales)
    foreach(FILE_PATH ${LOCALE_FILES})
        add_custom_command(TARGET ${TARGET_NAME} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${FILE_PATH}
            $<TARGET_FILE_DIR:${TARGET_NAME}>/locales/)
    endforeach()
    add_custom_command(TARGET ${TARGET_NAME} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
        ${CMAKE_CURRENT_SOURCE_DIR}/roms.db
        $<TARGET_FILE_DIR:${TARGET_NAME}>/roms.db || ${CMAKE_COMMAND} -E true)
endif()


if(NOT WIN32 AND NOT ANDROID AND NOT IOS AND NOT CASIOEMU_WEB AND NOT APPLE)
    if(BUILD_EXECUTABLE)
        target_link_options(${TARGET_NAME} PRIVATE "-static-libgcc" "-static-libstdc++")
    endif()
endif()

if(CASIOEMU_ENABLE_SENTRY AND NOT ANDROID AND NOT IOS AND NOT CASIOEMU_WEB)
    if(TARGET crashpad_handler)
        add_custom_command(TARGET ${TARGET_NAME} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<TARGET_FILE:crashpad_handler>
            $<TARGET_FILE_DIR:${TARGET_NAME}>/
        )
    endif()
endif()

# Test/helper binaries compile the same plugin sources, so give them the same
# platform tags as the main target.  casioemu_apply_platform_tags() silently
# skips targets that were not created on this platform.
casioemu_apply_platform_tags(
    casioemu_settings_smoke
    casioemu_eps6800_adapter_smoke
    casioemu_screen_thread_lifetime
    casioemu_plugin_unload_fixture
    casioemu_plugin_window_fixture
    casioemu_plugin_badapi_fixture
    casioemu_plugin_badabi_fixture
    casioemu_plugin_loader_smoke
    casioemu_plugin_registry_headless
)
