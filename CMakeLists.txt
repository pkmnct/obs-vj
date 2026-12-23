cmake_minimum_required(VERSION 3.28)

project(obs-projection-mapping VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

option(PM_BUILD_PLUGIN "Build the OBS plugin (requires the libobs SDK and Qt6)" ON)
option(PM_WARNINGS_AS_ERRORS "Treat compiler warnings as errors (used in CI)" OFF)
option(PM_BUILD_MIDI "Build MIDI input (fetches libremidi; needs no OBS or Qt)" ON)
option(PM_PACKAGE_LAYOUT "Install as a self-contained plugin folder (bin/64bit, data) instead of the OBS rundir layout" OFF)

include(CTest)

# libremidi, pinned to v5.4.3. Fetched before our warning flags are set so
# its sources build with its own. Each platform gets its default MIDI 1
# backend (WinMM, CoreMIDI, ALSA); WinMM goes through Windows MIDI Services
# where installed, so ports are shared with other apps. The UWP and MIDI 2
# backends would download Windows SDK packages at configure time.
if(PM_BUILD_MIDI)
  include(FetchContent)
  set(LIBREMIDI_NO_WINUWP ON CACHE BOOL "" FORCE)
  set(LIBREMIDI_NO_WINMIDI ON CACHE BOOL "" FORCE)
  set(LIBREMIDI_DOWNLOAD_CPPWINRT OFF CACHE BOOL "" FORCE)
  set(LIBREMIDI_NO_NETWORK ON CACHE BOOL "" FORCE)
  set(LIBREMIDI_NO_KEYBOARD ON CACHE BOOL "" FORCE)
  set(LIBREMIDI_NO_KDMAPI ON CACHE BOOL "" FORCE)
  set(LIBREMIDI_NO_BOOST ON CACHE BOOL "" FORCE)
  set(LIBREMIDI_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(LIBREMIDI_TESTS OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(
    libremidi
    GIT_REPOSITORY https://github.com/celtera/libremidi.git
    GIT_TAG 390707b5d18b590509e823386f03fa712ef6ac1b # v5.4.3
    # Lets MIDI Start/Continue/Stop through on WinMM (fixed upstream after v5.4.3).
    PATCH_COMMAND ${CMAKE_COMMAND} -DSOURCE_DIR=<SOURCE_DIR> -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/patch-libremidi.cmake
    UPDATE_DISCONNECTED ON
    EXCLUDE_FROM_ALL # linked statically; keeps its headers out of our install
  )
  FetchContent_MakeAvailable(libremidi)
endif()

# Snappy 1.2.2 (BSD-3-Clause) unpacks and packs HAP frames, and stb_dxt
# (public domain, one header) compresses the textures HAP stores. Pinned by
# commit, fetched before our warning flags are set.
include(FetchContent)
set(SNAPPY_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(SNAPPY_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
set(SNAPPY_FUZZING_BUILD OFF CACHE BOOL "" FORCE)
set(SNAPPY_INSTALL OFF CACHE BOOL "" FORCE)
set(SNAPPY_REQUIRE_AVX OFF CACHE BOOL "" FORCE)
set(SNAPPY_REQUIRE_AVX2 OFF CACHE BOOL "" FORCE)
# Snappy only checks that the compiler accepts BMI2 and CRC32 code, not that
# the CPU runs it; keep to what every x64 CPU does.
set(SNAPPY_HAVE_BMI2 OFF CACHE INTERNAL "" FORCE)
set(SNAPPY_HAVE_X86_CRC32 OFF CACHE INTERNAL "" FORCE)
FetchContent_Declare(
  snappy
  GIT_REPOSITORY https://github.com/google/snappy.git
  GIT_TAG 6af9287fbdb913f0794d0148c6aa43b58e63c8e3 # 1.2.2
  UPDATE_DISCONNECTED ON
  EXCLUDE_FROM_ALL
)
# Snappy declares an old minimum CMake version that CMake 4 refuses.
if(DEFINED CMAKE_POLICY_VERSION_MINIMUM)
  set(_pm_policy_min "${CMAKE_POLICY_VERSION_MINIMUM}")
endif()
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
FetchContent_MakeAvailable(snappy)
# Third-party code: not held to our warnings, or to the -Werror and
# -Wshorten-64-to-32 the OBS macOS build sets for every Xcode target.
if(NOT MSVC)
  target_compile_options(snappy PRIVATE -w)
  set_target_properties(snappy PROPERTIES XCODE_ATTRIBUTE_GCC_TREAT_WARNINGS_AS_ERRORS NO
                                          XCODE_ATTRIBUTE_GCC_WARN_64_TO_32_BIT_CONVERSION NO)
  # Snappy's AVX copy runs whenever the compiler targets AVX (some Linux
  # compilers do by default), but its header only comes with the BMI2 and
  # CRC32 paths turned off above. Build it for plain x86-64, like Windows.
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
    target_compile_options(snappy PRIVATE -mno-avx)
  endif()
endif()
if(DEFINED _pm_policy_min)
  set(CMAKE_POLICY_VERSION_MINIMUM "${_pm_policy_min}")
else()
  unset(CMAKE_POLICY_VERSION_MINIMUM)
endif()
FetchContent_Declare(
  stb_dxt
  URL https://raw.githubusercontent.com/nothings/stb/21866938dc8288aec83f31bb02e655a0d3847cd7/stb_dxt.h
  URL_HASH SHA256=8f1a6cc3af7057679a36d32915aff15894521170bcdf95f47c101fdbb1f90500
  DOWNLOAD_NO_EXTRACT TRUE
)
FetchContent_MakeAvailable(stb_dxt)

if(MSVC)
  # Third-party headers (<obs.h>, Qt, Windows SDK) are external and not
  # held to our warning level.
  add_compile_options(/W4 /permissive- /utf-8 /external:anglebrackets /external:W0)
  if(PM_WARNINGS_AS_ERRORS)
    add_compile_options(/WX)
  endif()
else()
  add_compile_options(-Wall -Wextra -Wpedantic)
  if(PM_WARNINGS_AS_ERRORS)
    add_compile_options(-Werror)
  endif()
endif()

# Mapping and mixer core: geometry and data models with no OBS or Qt
# dependency.
add_library(projection-core STATIC src/core/geometry.cpp src/core/layout.cpp src/core/mixer.cpp src/core/midi.cpp src/core/tempo.cpp)
target_sources(projection-core PRIVATE src/core/midi-clock.cpp)
target_sources(projection-core PRIVATE src/core/clip.cpp src/core/clip-analysis.cpp)
target_sources(projection-core PRIVATE src/core/hap.cpp src/core/hap.hpp)
target_include_directories(projection-core SYSTEM PRIVATE "${stb_dxt_SOURCE_DIR}")
target_link_libraries(projection-core PUBLIC snappy)
target_include_directories(projection-core PUBLIC src)
target_sources(projection-core PRIVATE src/core/prodj.cpp src/core/prodj.hpp)

# Pro DJ Link listener: UDP sockets over the core's packet parsing. No OBS
# or Qt, so prodj-probe builds with the core too.
add_library(prodj-listener STATIC src/plugin/tempo/prodj-listener.cpp src/plugin/tempo/prodj-listener.hpp)
find_package(Threads REQUIRED)
target_link_libraries(prodj-listener PUBLIC projection-core Threads::Threads)
if(WIN32)
  target_link_libraries(prodj-listener PRIVATE ws2_32 iphlpapi)
endif()
add_executable(prodj-probe tools/prodj-probe.cpp)
target_link_libraries(prodj-probe PRIVATE prodj-listener)
target_sources(projection-core PRIVATE src/core/beat-detect.cpp src/core/audio-analysis.cpp src/core/audio-input.cpp)
target_sources(projection-core PRIVATE src/core/visualizer.cpp src/core/visualizer.hpp)

# MIDI input: ports, hot-plug and message parsing on top of libremidi. No
# OBS or Qt, so it builds (with midi-probe) on any platform.
if(PM_BUILD_MIDI)
  add_library(midi-input STATIC src/plugin/midi/midi-input.cpp src/plugin/midi/midi-input.hpp)
  target_link_libraries(midi-input PUBLIC projection-core libremidi::libremidi)
  add_executable(midi-probe tools/midi-probe.cpp)
  target_link_libraries(midi-probe PRIVATE midi-input)
endif()

if(BUILD_TESTING)
  add_executable(core-tests tests/core-tests.cpp)
  target_link_libraries(core-tests PRIVATE projection-core)
  add_test(NAME core-tests COMMAND core-tests)
  add_executable(mixer-tests tests/mixer-tests.cpp)
  target_link_libraries(mixer-tests PRIVATE projection-core)
  add_test(NAME mixer-tests COMMAND mixer-tests)
  add_executable(midi-tests tests/midi-tests.cpp)
  target_link_libraries(midi-tests PRIVATE projection-core)
  add_test(NAME midi-tests COMMAND midi-tests)
  add_executable(tempo-tests tests/tempo-tests.cpp)
  target_link_libraries(tempo-tests PRIVATE projection-core)
  add_test(NAME tempo-tests COMMAND tempo-tests)
  add_executable(midi-clock-tests tests/midi-clock-tests.cpp)
  target_link_libraries(midi-clock-tests PRIVATE projection-core)
  add_test(NAME midi-clock-tests COMMAND midi-clock-tests)
  add_executable(prodj-tests tests/prodj-tests.cpp)
  target_link_libraries(prodj-tests PRIVATE projection-core)
  add_test(NAME prodj-tests COMMAND prodj-tests)
  add_executable(beat-detect-tests tests/beat-detect-tests.cpp)
  target_link_libraries(beat-detect-tests PRIVATE projection-core)
  add_test(NAME beat-detect-tests COMMAND beat-detect-tests)
  add_executable(audio-analysis-tests tests/audio-analysis-tests.cpp)
  target_link_libraries(audio-analysis-tests PRIVATE projection-core)
  add_test(NAME audio-analysis-tests COMMAND audio-analysis-tests)
  add_executable(audio-input-tests tests/audio-input-tests.cpp)
  target_link_libraries(audio-input-tests PRIVATE projection-core)
  add_test(NAME audio-input-tests COMMAND audio-input-tests)
  add_executable(clip-tests tests/clip-tests.cpp)
  target_link_libraries(clip-tests PRIVATE projection-core)
  add_test(NAME clip-tests COMMAND clip-tests)
  add_executable(hap-tests tests/hap-tests.cpp)
  target_link_libraries(hap-tests PRIVATE projection-core)
  add_test(NAME hap-tests COMMAND hap-tests)
  add_executable(visualizer-tests tests/visualizer-tests.cpp)
  target_link_libraries(visualizer-tests PRIVATE projection-core)
  add_test(NAME visualizer-tests COMMAND visualizer-tests)
endif()

if(NOT PM_BUILD_PLUGIN)
  return()
endif()

if(NOT WIN32 AND NOT APPLE)
  message(FATAL_ERROR "The plugin targets Windows and macOS (set PM_BUILD_PLUGIN=OFF to build the core)")
endif()
if(APPLE)
  enable_language(OBJCXX)
endif()
if(NOT PM_BUILD_MIDI)
  message(FATAL_ERROR "The plugin needs MIDI input (PM_BUILD_MIDI=ON)")
endif()

# The OBS SDK location differs per platform: the build tree and the
# prebuilt dependency packages are named after the platform.
if(APPLE)
  if(CMAKE_OSX_ARCHITECTURES)
    list(GET CMAKE_OSX_ARCHITECTURES 0 _pm_arch)
  else()
    set(_pm_arch "${CMAKE_HOST_SYSTEM_PROCESSOR}")
  endif()
  set(_pm_obs_build_dir "build_macos_${_pm_arch}")
  set(_pm_obs_deps_glob "obs-deps-*-universal")
  set(_pm_prefix_file "prefix-path-macos-${_pm_arch}.txt")
else()
  set(_pm_obs_build_dir "build_x64")
  set(_pm_obs_deps_glob "obs-deps-*-x64")
  set(_pm_prefix_file "prefix-path.txt")
endif()

# Building against an OBS source checkout: find its installed SDK and the
# prebuilt dependencies (including Qt) it downloaded, whatever their date.
set(OBS_SOURCE_DIR "$ENV{OBS_SOURCE_DIR}" CACHE PATH "OBS source checkout (built, SDK installed to <build dir>/sdk)")
if(OBS_SOURCE_DIR)
  file(GLOB _obs_deps LIST_DIRECTORIES true "${OBS_SOURCE_DIR}/.deps/${_pm_obs_deps_glob}")
  list(APPEND CMAKE_PREFIX_PATH "${OBS_SOURCE_DIR}/${_pm_obs_build_dir}/sdk" ${_obs_deps})
  if(APPLE)
    list(APPEND CMAKE_PREFIX_PATH "${OBS_SOURCE_DIR}/${_pm_obs_build_dir}/sdk/Frameworks")
  endif()
endif()

# Or the SDK from scripts/setup-obs-sdk.ps1 (Windows) or setup-obs-sdk.sh
# (macOS), which record where they put the SDK and its prebuilt dependencies.
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/.deps/${_pm_prefix_file}")
  file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/.deps/${_pm_prefix_file}" _pm_sdk_prefix)
  list(APPEND CMAKE_PREFIX_PATH ${_pm_sdk_prefix})
  if(APPLE)
    # libobs is a framework inside the SDK's Frameworks folder.
    foreach(_prefix IN LISTS _pm_sdk_prefix)
      list(APPEND CMAKE_PREFIX_PATH "${_prefix}/Frameworks")
    endforeach()
  endif()
  list(FILTER _pm_sdk_prefix INCLUDE REGEX "/obs-deps-[^/]*$")
  list(APPEND _obs_deps ${_pm_sdk_prefix})
endif()

find_package(libobs REQUIRED)
find_package(obs-frontend-api REQUIRED)
find_package(Qt6 REQUIRED COMPONENTS Widgets)

# Ableton Link 4.1.1, pinned by commit, with its asio-standalone submodule.
# Header-only: its own CMakeLists (examples, tests) is skipped and only its
# target is defined. Link is GPL-2.0-or-later, so it can be used in this
# GPL-3.0 plugin. Its config sets C++17 for the directory; we keep C++20.
include(FetchContent)
FetchContent_Declare(
  ableton_link
  GIT_REPOSITORY https://github.com/Ableton/link.git
  GIT_TAG 5ba907ae027a8c2ec8824463e37296dcefc5e9be # Link-4.1.1
  GIT_SUBMODULES modules/asio-standalone
  SOURCE_SUBDIR no-cmake-build
)
FetchContent_MakeAvailable(ableton_link)
include(${ableton_link_SOURCE_DIR}/AbletonLinkConfig.cmake)
set(CMAKE_CXX_STANDARD 20)

# The Link session (peers, tempo, beat, clock mapping) without OBS or Qt,
# and link-probe, which joins a session and prints it.
add_library(link-session STATIC src/plugin/tempo/link-session.cpp src/plugin/tempo/link-session.hpp)
target_link_libraries(link-session PUBLIC projection-core Ableton::Link)
if(WIN32)
  # asio: Windows 10 APIs; Link's network code needs these libraries.
  target_compile_definitions(link-session PUBLIC _WIN32_WINNT=0x0A00)
  target_link_libraries(link-session PUBLIC iphlpapi ws2_32 winmm)
endif()
add_executable(link-probe tools/link-probe.cpp)
target_link_libraries(link-probe PRIVATE link-session)

# FFmpeg for the Clip source: the headers and import libraries from the
# OBS prebuilt dependencies. At run time the plugin uses the libraries OBS
# itself loads (bin/64bit on Windows, OBS.app/Contents/Frameworks on macOS).
# An OBS checkout can hold several dependency packages: the newest is the
# one its current build uses.
set(_pm_ffmpeg_hints ${_obs_deps})
list(SORT _pm_ffmpeg_hints ORDER DESCENDING)
find_path(PM_FFMPEG_INCLUDE_DIR libavcodec/avcodec.h HINTS ${_pm_ffmpeg_hints} PATH_SUFFIXES include NO_DEFAULT_PATH)
find_path(PM_FFMPEG_INCLUDE_DIR libavcodec/avcodec.h PATH_SUFFIXES include REQUIRED)
set(_pm_ffmpeg_libraries "")
foreach(_lib IN ITEMS avcodec avformat avutil swscale)
  find_library(PM_FFMPEG_${_lib}_LIBRARY ${_lib} HINTS ${_pm_ffmpeg_hints} PATH_SUFFIXES lib NO_DEFAULT_PATH)
  find_library(PM_FFMPEG_${_lib}_LIBRARY ${_lib} PATH_SUFFIXES lib REQUIRED)
  list(APPEND _pm_ffmpeg_libraries "${PM_FFMPEG_${_lib}_LIBRARY}")
endforeach()
add_library(pm-ffmpeg INTERFACE)
target_include_directories(pm-ffmpeg SYSTEM INTERFACE "${PM_FFMPEG_INCLUDE_DIR}")
target_link_libraries(pm-ffmpeg INTERFACE ${_pm_ffmpeg_libraries})

# Clip decoding, frame cache and analysis: FFmpeg and libobs only, so the
# media tests can run them without the frontend or Qt.
add_library(
  clip-media
  STATIC
  src/plugin/clip/clip-analyzer.cpp
  src/plugin/clip/clip-analyzer.hpp
  src/plugin/clip/clip-cache.cpp
  src/plugin/clip/clip-cache.hpp
  src/plugin/clip/clip-convert.cpp
  src/plugin/clip/clip-convert.hpp
  src/plugin/clip/clip-decoder.cpp
  src/plugin/clip/clip-decoder.hpp
  src/plugin/clip/clip-sidecar.hpp
)
# FFmpeg first: libobs's own include path can hold an older dependency
# package's FFmpeg headers.
target_link_libraries(clip-media PUBLIC pm-ffmpeg projection-core OBS::libobs)

add_executable(hap-convert tools/hap-convert.cpp)
target_link_libraries(hap-convert PRIVATE clip-media)

add_library(obs-projection-mapping MODULE)
target_sources(
  obs-projection-mapping
  PRIVATE
    src/plugin/plugin-main.cpp
    src/plugin/canvas-snapshot.cpp
    src/plugin/canvas-snapshot.hpp
    src/plugin/control-dock.cpp
    src/plugin/control-dock.hpp
    src/plugin/dock-layouts.cpp
    src/plugin/dock-layouts.hpp
    src/plugin/identify-overlay.cpp
    src/plugin/identify-overlay.hpp
    src/plugin/mapping-controller.cpp
    src/plugin/mapping-controller.hpp
    src/plugin/mapping-editor.cpp
    src/plugin/mapping-editor.hpp
    src/plugin/monitors.cpp
    src/plugin/monitors.hpp
    src/plugin/output-window-platform.hpp
    src/plugin/output-window.cpp
    src/plugin/output-window.hpp
    src/plugin/renderer.cpp
    src/plugin/renderer.hpp
    src/plugin/surface-editor.cpp
    src/plugin/surface-editor.hpp
    src/plugin/mixer/channel-manager.cpp
    src/plugin/mixer/channel-manager.hpp
    src/plugin/mixer/compositor-filter.cpp
    src/plugin/mixer/compositor-filter.hpp
    src/plugin/mixer/clip-library.cpp
    src/plugin/mixer/clip-library.hpp
    src/plugin/mixer/mixer-dock.cpp
    src/plugin/mixer/mixer-dock.hpp
    src/plugin/mixer/preview-atlas.cpp
    src/plugin/mixer/preview-atlas.hpp
    src/plugin/midi/midi-dialog.cpp
    src/plugin/midi/midi-dialog.hpp
    src/plugin/midi/midi-router.cpp
    src/plugin/midi/midi-router.hpp
    src/plugin/audio/audio-feed.cpp
    src/plugin/audio/audio-feed.hpp
    src/plugin/audio/audio-input-panel.cpp
    src/plugin/audio/audio-input-panel.hpp
    src/plugin/tempo/beat-modulate-filter.cpp
    src/plugin/tempo/beat-modulate-filter.hpp
    src/plugin/tempo/tempo-dock.cpp
    src/plugin/tempo/tempo-dock.hpp
    src/plugin/tempo/audio-input.cpp
    src/plugin/tempo/audio-input.hpp
    src/plugin/tempo/tempo-inputs.cpp
    src/plugin/tempo/tempo-service.cpp
    src/plugin/tempo/tempo-service.hpp
    src/plugin/tempo/link-input.cpp
    src/plugin/tempo/link-input.hpp
    src/plugin/tempo/midi-clock-input.cpp
    src/plugin/tempo/midi-clock-input.hpp
    src/plugin/tempo/prodj-input.cpp
    src/plugin/tempo/prodj-input.hpp
    src/plugin/clip/clip-source.cpp
    src/plugin/clip/clip-source.hpp
)
set_target_properties(obs-projection-mapping PROPERTIES AUTOMOC ON PREFIX "")
target_compile_definitions(obs-projection-mapping PRIVATE PM_VERSION="${PROJECT_VERSION}")
if(WIN32)
  target_sources(obs-projection-mapping PRIVATE src/plugin/monitors-windows.cpp)
  target_compile_definitions(obs-projection-mapping PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
elseif(APPLE)
  target_sources(
    obs-projection-mapping PRIVATE src/plugin/monitors-macos.cpp src/plugin/output-window-macos.mm
                                   src/plugin/audio/mic-permission-macos.mm
  )
  target_link_libraries(
    obs-projection-mapping PRIVATE "-framework Cocoa" "-framework ApplicationServices" "-framework CoreFoundation"
                                   "-framework AVFoundation"
  )
  # OBS loads macOS plugins as bundles, either from
  # ~/Library/Application Support/obs-studio/plugins/<name>.plugin or from
  # inside OBS.app. The data folder lives in Contents/Resources.
  set_target_properties(
    obs-projection-mapping
    PROPERTIES
      BUNDLE ON
      BUNDLE_EXTENSION plugin
      MACOSX_BUNDLE_GUI_IDENTIFIER "com.pkmnct.obs-projection-mapping"
      XCODE_ATTRIBUTE_PRODUCT_BUNDLE_IDENTIFIER "com.pkmnct.obs-projection-mapping"
      MACOSX_BUNDLE_BUNDLE_NAME "obs-projection-mapping"
      MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}"
      MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}"
  )
  file(GLOB_RECURSE _pm_data_files CONFIGURE_DEPENDS RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}/data" "${CMAKE_CURRENT_SOURCE_DIR}/data/*")
  foreach(_file IN LISTS _pm_data_files)
    get_filename_component(_dir "${_file}" DIRECTORY)
    target_sources(obs-projection-mapping PRIVATE "data/${_file}")
    set_source_files_properties("data/${_file}" PROPERTIES MACOSX_PACKAGE_LOCATION "Resources/${_dir}")
  endforeach()
  # An installed plugin resolves libobs, Qt and the frontend API from the
  # OBS.app that loads it, whether it sits in OBS.app/Contents/PlugIns or in
  # ~/Library/Application Support/obs-studio/plugins.
  set_property(
    TARGET obs-projection-mapping
    APPEND
    PROPERTY INSTALL_RPATH "@loader_path/../../../../Frameworks" "/Applications/OBS.app/Contents/Frameworks"
  )
  set_property(TARGET obs-projection-mapping PROPERTY BUILD_WITH_INSTALL_RPATH OFF)
  # Apple Silicon refuses unsigned code; ad-hoc sign so a local build loads.
  # Release zips are ad-hoc signed only, not Developer ID signed or notarized
  # (the README covers clearing the download quarantine flag).
  add_custom_command(
    TARGET obs-projection-mapping
    POST_BUILD
    COMMAND codesign --force --sign - "$<TARGET_BUNDLE_DIR:obs-projection-mapping>"
    VERBATIM
  )
endif()

# Layout and mixer serialization only need libobs's obs_data, so they are a
# separate library that tests can link without the frontend or Qt.
add_library(
  projection-store
  STATIC
  src/plugin/layout-store.cpp
  src/plugin/layout-store.hpp
  src/plugin/mixer/mixer-store.cpp
  src/plugin/mixer/mixer-store.hpp
  src/plugin/midi/midi-store.cpp
  src/plugin/midi/midi-store.hpp
)
target_link_libraries(projection-store PUBLIC projection-core OBS::libobs)

target_link_libraries(
  obs-projection-mapping
  PRIVATE projection-core projection-store midi-input OBS::libobs OBS::obs-frontend-api Qt6::Widgets
)
target_link_libraries(obs-projection-mapping PRIVATE link-session)
target_link_libraries(obs-projection-mapping PRIVATE prodj-listener)
target_link_libraries(obs-projection-mapping PRIVATE clip-media)

# The MilkDrop source: libprojectM on an OpenGL context of our own. On
# Windows projectM runs in a helper process, pm-milkdrop-helper.exe, next to
# the plugin (see src/plugin/visualizer/helper-protocol.hpp); on macOS in
# OBS's process.
include(cmake/projectm.cmake)
target_sources(
  obs-projection-mapping
  PRIVATE
    src/plugin/visualizer/milkdrop-source.cpp
    src/plugin/visualizer/milkdrop-source.hpp
    src/plugin/visualizer/preset-browser-dock.cpp
    src/plugin/visualizer/preset-browser-dock.hpp
    src/plugin/visualizer/preset-library.cpp
    src/plugin/visualizer/preset-library.hpp
    src/plugin/visualizer/projectm-engine.hpp
    src/plugin/visualizer/projectm-renderer.cpp
    src/plugin/visualizer/projectm-renderer.hpp
)
if(WIN32)
  target_sources(obs-projection-mapping PRIVATE src/plugin/visualizer/helper-protocol.hpp)
  target_link_libraries(obs-projection-mapping PRIVATE wtsapi32)
  add_executable(
    pm-milkdrop-helper
    src/plugin/visualizer/milkdrop-helper.cpp
    src/plugin/visualizer/helper-protocol.hpp
    src/plugin/visualizer/projectm-engine.cpp
    src/plugin/visualizer/projectm-engine.hpp
    src/plugin/visualizer/gl-context.hpp
    src/plugin/visualizer/gl-context-windows.cpp
    src/plugin/visualizer/viz-platform.hpp
  )
  target_compile_definitions(pm-milkdrop-helper PRIVATE PM_VIZ_HELPER NOMINMAX WIN32_LEAN_AND_MEAN)
  target_link_libraries(pm-milkdrop-helper PRIVATE projection-core pm-projectm)
  # Built next to the plugin, where it looks for it.
  set_target_properties(pm-milkdrop-helper PROPERTIES RUNTIME_OUTPUT_DIRECTORY "$<TARGET_FILE_DIR:obs-projection-mapping>")
  add_dependencies(obs-projection-mapping pm-milkdrop-helper)
else()
  target_sources(
    obs-projection-mapping
    PRIVATE
      src/plugin/visualizer/projectm-engine.cpp
      src/plugin/visualizer/gl-context.hpp
      src/plugin/visualizer/gl-context-macos.cpp
      src/plugin/visualizer/viz-platform.hpp
  )
  target_link_libraries(obs-projection-mapping PRIVATE pm-projectm)
endif()

if(BUILD_TESTING)
  add_executable(layout-store-tests tests/layout-store-tests.cpp)
  target_link_libraries(layout-store-tests PRIVATE projection-store)
  add_test(NAME layout-store-tests COMMAND layout-store-tests)
  add_executable(mixer-store-tests tests/mixer-store-tests.cpp)
  target_link_libraries(mixer-store-tests PRIVATE projection-store)
  add_test(NAME mixer-store-tests COMMAND mixer-store-tests)
  add_executable(midi-store-tests tests/midi-store-tests.cpp)
  target_link_libraries(midi-store-tests PRIVATE projection-store)
  add_test(NAME midi-store-tests COMMAND midi-store-tests)
  add_executable(clip-media-tests tests/clip-media-tests.cpp)
  target_link_libraries(clip-media-tests PRIVATE clip-media)
  add_test(NAME clip-media-tests COMMAND clip-media-tests)
  set_tests_properties(clip-media-tests PROPERTIES WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
  if(WIN32)
    # obs.dll is in the SDK; its own dependencies (FFmpeg, zlib, ...) are in
    # the OBS prebuilt dependencies. Without them Windows shows a loader
    # dialog and the test hangs.
    set(_test_path "PATH=path_list_prepend:$<TARGET_FILE_DIR:OBS::libobs>")
    foreach(_dep IN LISTS _obs_deps)
      if(EXISTS "${_dep}/bin")
        list(APPEND _test_path "PATH=path_list_prepend:${_dep}/bin")
      endif()
    endforeach()
    set_tests_properties(layout-store-tests mixer-store-tests midi-store-tests PROPERTIES ENVIRONMENT_MODIFICATION "${_test_path}")
    set_tests_properties(clip-media-tests PROPERTIES ENVIRONMENT_MODIFICATION "${_test_path}")
  elseif(APPLE)
    # libobs links FFmpeg and friends through @rpath, which resolves into the
    # OBS prebuilt dependencies.
    set(_test_path "")
    foreach(_dep IN LISTS _obs_deps)
      if(EXISTS "${_dep}/lib")
        list(APPEND _test_path "DYLD_LIBRARY_PATH=path_list_prepend:${_dep}/lib")
      endif()
    endforeach()
    set_tests_properties(layout-store-tests mixer-store-tests midi-store-tests PROPERTIES ENVIRONMENT_MODIFICATION "${_test_path}")
    set_tests_properties(clip-media-tests PROPERTIES ENVIRONMENT_MODIFICATION "${_test_path}")
  endif()
endif()

if(APPLE)
  # The bundle carries its own data. Release layout: the install prefix is
  # the folder OBS scans, ~/Library/Application Support/obs-studio/plugins;
  # the default prefix is a development OBS's Contents/PlugIns.
  install(TARGETS obs-projection-mapping BUNDLE DESTINATION . LIBRARY DESTINATION .)
  # Installing rewrites the rpath, which invalidates the build's signature.
  install(CODE "execute_process(COMMAND codesign --force --sign - \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/obs-projection-mapping.plugin\")")
elseif(PM_PACKAGE_LAYOUT)
  # Release layout: the install prefix is the plugin folder OBS loads from
  # %ProgramData%/obs-studio/plugins/obs-projection-mapping.
  install(TARGETS obs-projection-mapping LIBRARY DESTINATION bin/64bit RUNTIME DESTINATION bin/64bit)
  install(TARGETS pm-milkdrop-helper RUNTIME DESTINATION bin/64bit)
  install(DIRECTORY data/ DESTINATION data)
else()
  # Installs with the same layout as an OBS install or build rundir, so
  #   cmake --install <build> --prefix <obs rundir>
  # drops the plugin straight into a development OBS.
  install(TARGETS obs-projection-mapping LIBRARY DESTINATION obs-plugins/64bit RUNTIME DESTINATION obs-plugins/64bit)
  install(FILES $<TARGET_PDB_FILE:obs-projection-mapping> DESTINATION obs-plugins/64bit OPTIONAL)
  install(TARGETS pm-milkdrop-helper RUNTIME DESTINATION obs-plugins/64bit)
  install(FILES $<TARGET_PDB_FILE:pm-milkdrop-helper> DESTINATION obs-plugins/64bit OPTIONAL)
  install(DIRECTORY data/ DESTINATION data/obs-plugins/obs-projection-mapping)
endif()
