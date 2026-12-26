cmake_minimum_required(VERSION 3.22)
project(Labrador VERSION 2.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# Renderer floor: desktop = GL3, Android = GLES3, Raspberry Pi = GLES2 (Pi 3 and up)
option(LABRADOR_GLES2 "Target OpenGL ES 2.0 (Raspberry Pi builds)" OFF)

# Self-contained release builds: link libusb from its static archive instead
# of a bundled shared library (macOS .app, Linux AppImage, Windows exe).
# Needed even under MinGW's -static: pkg-config's imported target resolves
# libusb to the absolute path of the .dll.a, which bypasses -static's
# archive preference.
option(LABRADOR_STATIC_LIBUSB "Link libusb statically" OFF)

# AppImage builds: bake the C++ runtime into the binary so the AppImage runs
# on hosts with an older libstdc++ than the build machine's (this replaces
# the old Qt-era AppRun libstdc++ version-check hack).  --exclude-libs keeps
# the static runtime's symbols out of the dynamic symbol table so the host's
# dlopen'd Mesa drivers can't bind to them.
option(LABRADOR_STATIC_RUNTIME "Statically link libstdc++/libgcc" OFF)
if(LABRADOR_STATIC_RUNTIME)
    add_link_options(-static-libstdc++ -static-libgcc -Wl,--exclude-libs,ALL)
endif()

# Windows ships a single self-contained exe: libgcc/libstdc++/winpthread come
# from MSYS2's static archives and libusb is built in-tree (system DLLs stay
# dynamic).
if(MINGW)
    add_link_options(-static)
endif()

# Labrador hardware sends signed chars; some ARM ABIs default to unsigned char
# (espotek-org/Labrador#231)
if(NOT MSVC)
    add_compile_options(-fsigned-char)
endif()

# 32-bit x86 GCC does double arithmetic on the x87 unit, which keeps
# intermediates in 80-bit precision, so a comparison at an exact limit could
# answer differently from every 64-bit build (6 Vpp on 3.6 V against librador's
# 9.6 V limit was refused only on i386 and Win32).  SSE2 does it in IEEE double
# like the other builds; every x86 CPU since the Pentium 4 has it.
if(NOT MSVC AND CMAKE_SIZEOF_VOID_P EQUAL 4
   AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(i.86|x86|X86|AMD64|x86_64)$")
    add_compile_options(-msse2 -mfpmath=sse)
endif()

# exprtk's template instantiations overflow the default PE/COFF section limit
# ("too many sections" from as.exe), so MinGW needs big-obj support
if(MINGW)
    add_compile_options(-Wa,-mbig-obj)
endif()

# --- SDL3 (Brent's fork, adds SDL_PinchFingerEvent) ---
# Desktop: static. Android: shared, because SDLActivity System.loadLibrary()s it.
if(ANDROID)
    set(SDL_SHARED ON CACHE BOOL "" FORCE)
    set(SDL_STATIC OFF CACHE BOOL "" FORCE)
else()
    set(SDL_SHARED OFF CACHE BOOL "" FORCE)
    set(SDL_STATIC ON CACHE BOOL "" FORCE)
endif()
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
# SDL's HIDAPI joystick backend wants a SHARED libusb it can dlopen; the
# release builds provide only a static archive (configure hard-errors on a
# static-only prefix) and the app has no HIDAPI devices.  The native HIDAPI
# drivers (IOKit/hidraw/Windows HID) are unaffected.
set(SDL_HIDAPI_LIBUSB OFF CACHE BOOL "" FORCE)
add_subdirectory(deps/SDL EXCLUDE_FROM_ALL)
if(ANDROID)
    set(SDL_LIB SDL3::SDL3-shared)
else()
    set(SDL_LIB SDL3::SDL3-static)
endif()

# --- Dear ImGui (Brent's fork: custom_imgui touch widgets, pinch plumbing) + ImPlot ---
file(GLOB IMGUI_SOURCES CONFIGURE_DEPENDS deps/imgui/*.cpp)
file(GLOB IMPLOT_SOURCES CONFIGURE_DEPENDS deps/implot/*.cpp)
if(WIN32 AND NOT ANDROID)
    set(IMGUI_RENDER_BACKEND deps/imgui/backends/imgui_impl_dx11.cpp)
else()
    set(IMGUI_RENDER_BACKEND deps/imgui/backends/imgui_impl_opengl3.cpp)
endif()
add_library(imgui STATIC
    ${IMGUI_SOURCES}
    deps/imgui/backends/imgui_impl_sdl3.cpp
    ${IMGUI_RENDER_BACKEND}
    deps/imgui/misc/cpp/imgui_stdlib.cpp
    ${IMPLOT_SOURCES}
)
target_include_directories(imgui PUBLIC deps/imgui deps/imgui/backends deps/implot)
target_link_libraries(imgui PUBLIC ${SDL_LIB})
if(WIN32 AND NOT ANDROID)
    target_compile_definitions(imgui PRIVATE IMGUI_IMPL_DX11_PRECOMPILED_SHADERS)
    target_include_directories(imgui PRIVATE src)
endif()
if(ANDROID)
    target_compile_definitions(imgui PUBLIC IMGUI_IMPL_OPENGL_ES3)
elseif(LABRADOR_GLES2)
    target_compile_definitions(imgui PUBLIC IMGUI_IMPL_OPENGL_ES2)
endif()

# --- Dear ImGui Test Engine (QA builds: cmake -DLABRADOR_QA=ON) ---
# In-process UI test framework + the app's --qa headless runner (src/qa/).
# Off by default. deps/imgui_test_engine/LICENSE.txt: free for open source.
option(LABRADOR_QA "Build with Dear ImGui Test Engine and the --qa test runner" OFF)
if(LABRADOR_QA)
    file(GLOB IMGUI_TE_SOURCES CONFIGURE_DEPENDS deps/imgui_test_engine/*.cpp)
    target_sources(imgui PRIVATE ${IMGUI_TE_SOURCES})
    target_include_directories(imgui PUBLIC deps/imgui_test_engine)
    target_compile_definitions(imgui PUBLIC
        IMGUI_ENABLE_TEST_ENGINE                         # imgui.cpp item hooks
        IMGUI_TEST_ENGINE_ENABLE_COROUTINE_STDTHREAD_IMPL=1
        LABRADOR_QA)
endif()

# --- librador (canonical merged copy) + libdfuprog (firmware flashing) ---
# Windows: librador's libusb is built from the in-tree copy
# (cmake/BundledLibusb.cmake).  libdfuprog doesn't use it there: it flashes
# through libusb0.dll (libdfuprog/win32).
if(WIN32 AND NOT ANDROID)
    option(LABRADOR_BUNDLED_LIBUSB "Build the in-tree patched libusb (Windows)" ON)
endif()
if(LABRADOR_BUNDLED_LIBUSB AND WIN32 AND NOT ANDROID)
    include(cmake/BundledLibusb.cmake)
endif()
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../libdfuprog
                 ${CMAKE_CURRENT_BINARY_DIR}/libdfuprog EXCLUDE_FROM_ALL)
file(GLOB LIBRADOR_SOURCES CONFIGURE_DEPENDS librador/*.cpp)
add_library(librador STATIC ${LIBRADOR_SOURCES})
target_include_directories(librador PUBLIC
    librador
    ${CMAKE_CURRENT_SOURCE_DIR}/../libdfuprog
)
target_link_libraries(librador PUBLIC ${SDL_LIB} libdfuprog)
target_compile_definitions(librador PUBLIC LIBRADOR_ENABLE_LOGGING)
if(ANDROID)
    target_compile_definitions(librador PUBLIC PLATFORM_ANDROID)
    # Prebuilt per-ABI libusb (Android build of libusb with fd-wrap support)
    add_library(libusb_android SHARED IMPORTED)
    set_target_properties(libusb_android PROPERTIES IMPORTED_LOCATION
        ${CMAKE_CURRENT_SOURCE_DIR}/deps/libusb-android/android/${ANDROID_ABI}/libusb1.0.so)
    target_include_directories(librador PUBLIC deps/libusb-android)
    target_link_libraries(librador PUBLIC libusb_android android log)
elseif(TARGET labrador_libusb)
    target_link_libraries(librador PUBLIC labrador_libusb)
else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(LIBUSB REQUIRED IMPORTED_TARGET libusb-1.0)
    if(LABRADOR_STATIC_LIBUSB)
        # Link the archive by absolute path (a plain -lusb-1.0 would prefer a
        # .dylib/.so sitting next to it), then append Libs.private: frameworks
        # via STATIC_LDFLAGS_OTHER plus any extra -l deps (e.g. objc).
        find_library(LIBUSB_STATIC_ARCHIVE NAMES libusb-1.0.a
                     HINTS ${LIBUSB_STATIC_LIBRARY_DIRS} ${LIBUSB_LIBRARY_DIRS})
        if(NOT LIBUSB_STATIC_ARCHIVE)
            message(FATAL_ERROR "LABRADOR_STATIC_LIBUSB=ON but libusb-1.0.a was not found")
        endif()
        set(LIBUSB_STATIC_DEPS ${LIBUSB_STATIC_LIBRARIES})
        list(REMOVE_ITEM LIBUSB_STATIC_DEPS usb-1.0)
        target_include_directories(librador PUBLIC ${LIBUSB_STATIC_INCLUDE_DIRS})
        target_link_libraries(librador PUBLIC ${LIBUSB_STATIC_ARCHIVE}
            ${LIBUSB_STATIC_DEPS} ${LIBUSB_STATIC_LDFLAGS_OTHER})
    else()
        target_link_libraries(librador PUBLIC PkgConfig::LIBUSB)
    endif()
endif()

# --- Measurement code shared by labrador-cli and the app's --auto-qa (desktop) ---
if(NOT ANDROID)
    file(GLOB MEASURE_SOURCES CONFIGURE_DEPENDS measure/*.cpp)
    add_library(labrador_measure STATIC ${MEASURE_SOURCES})
    target_include_directories(labrador_measure PUBLIC measure)
    target_link_libraries(labrador_measure PUBLIC librador)
endif()

# --- Application ---
file(GLOB_RECURSE APP_SOURCES CONFIGURE_DEPENDS src/*.cpp)
if(ANDROID)
    # --auto-qa drives the board through desktop-only librador calls.
    list(FILTER APP_SOURCES EXCLUDE REGEX "/src/autoqa/")
    # ProcessRun runs the system curl for IssueReport, which Android skips
    # (#ifdef __ANDROID__): there is no curl there, and bionic declares
    # posix_spawn only from API 28 (minSdk is 25).
    list(FILTER APP_SOURCES EXCLUDE REGEX "/src/app/ProcessRun\\.cpp$")
endif()
if(ANDROID)
    add_library(labrador SHARED ${APP_SOURCES})
else()
    add_executable(labrador ${APP_SOURCES})
    if(WIN32)
        # GUI subsystem: no console window behind the app (SDL_main.h supplies
        # WinMain; main.cpp re-attaches to a parent terminal when there is one
        # so --qa/--smoke output still prints).  The resource embeds the app
        # icon (Explorer, taskbar, Start menu shortcuts) and version info.
        set_target_properties(labrador PROPERTIES WIN32_EXECUTABLE ON)
        enable_language(RC)
        set(LABRADOR_ICON "${CMAKE_CURRENT_SOURCE_DIR}/../Desktop_Interface/build_win/appicon.ico")
        configure_file(packaging/windows/labrador.rc.in "${CMAKE_CURRENT_BINARY_DIR}/labrador.rc" @ONLY)
        target_sources(labrador PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/labrador.rc")
    endif()
endif()
target_include_directories(labrador PRIVATE src deps)
# --auto-qa's report names the commit and version it tested. CI passes the
# release version (2.0.<run>); the commit is read when CMake configures, and
# is left empty (reported as null) where the tree is not a git checkout.
set(LABRADOR_VERSION "${PROJECT_VERSION}" CACHE STRING "Release version reported by --auto-qa")
execute_process(COMMAND git rev-parse HEAD
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    OUTPUT_VARIABLE LABRADOR_GIT_SHA OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
target_compile_definitions(labrador PRIVATE
    LABRADOR_VERSION="${LABRADOR_VERSION}" LABRADOR_GIT_SHA="${LABRADOR_GIT_SHA}")
target_link_libraries(labrador PRIVATE imgui librador)
if(NOT ANDROID)
    target_link_libraries(labrador PRIVATE labrador_measure)
endif()

if(NOT ANDROID)
    # Headless transport-integrity regression tool: connects exactly like the
    # app, streams modes 0 and 2 quiet + with a 354.1 Hz sine on the signal
    # generator (scope looped back), and prints librador's frame-validity
    # counters.  Expected on firmware 0x000D and later: 100.00% pass, 0 dropped.
    add_executable(librador_bulk_test tools/librador_bulk_test.cpp)
    target_link_libraries(librador_bulk_test PRIVATE librador)

    add_subdirectory(cli)
endif()

if(WIN32 AND NOT ANDROID)
    target_link_libraries(labrador PRIVATE d3d11 dxgi)
elseif(APPLE AND NOT ANDROID)
    find_package(OpenGL REQUIRED)
    target_link_libraries(labrador PRIVATE OpenGL::GL)
elseif(ANDROID)
    target_link_libraries(labrador PRIVATE android log EGL GLESv3)
elseif(LABRADOR_GLES2)
    target_link_libraries(labrador PRIVATE GLESv2)
else()
    find_package(OpenGL REQUIRED)
    target_link_libraries(labrador PRIVATE OpenGL::GL)
endif()

# Dev builds load assets from next to the binary; packaging replaces this
if(NOT ANDROID)
    add_custom_command(TARGET labrador POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            ${CMAKE_CURRENT_SOURCE_DIR}/assets
            $<TARGET_FILE_DIR:labrador>/assets
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            ${CMAKE_CURRENT_SOURCE_DIR}/firmware
            $<TARGET_FILE_DIR:labrador>/assets/firmware
    )
endif()
