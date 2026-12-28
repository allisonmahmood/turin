# Turin.app: a menu bar app (LSUIElement) around snap/'s screenshot side.
include(FetchContent)
FetchContent_Declare(sparkle
  URL https://github.com/sparkle-project/Sparkle/releases/download/2.11.0/Sparkle-2.11.0.tar.xz
  URL_HASH SHA256=34940e60a4f8a0b1c3bcbb8a6ecc15a0708b55d0b667e9a3bfc732df354bb89e
  SOURCE_DIR "${CMAKE_BINARY_DIR}/sparkle"
)
FetchContent_MakeAvailable(sparkle)

# The app's AppKit UI. turin-mac-tests links it too: toast.mm sends the
# notifications shared code asks for.
add_library(turin-mac-ui STATIC
  ui/login-item.h
  ui/login-item.mm
  ui/menu-bar.hpp
  ui/menu-bar.mm
  ui/onboarding.hpp
  ui/onboarding.mm
  ui/theme-bridge.hpp
  ui/theme-bridge.mm
  ui/toast.hpp
  ui/toast.mm
  ui/updater.h
  ui/updater.mm
)
target_include_directories(turin-mac-ui PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/ui")
target_compile_options(turin-mac-ui PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(turin-mac-ui PUBLIC omasnap-core Qt6::Widgets "-framework AppKit")
target_link_libraries(turin-mac-ui PRIVATE
  "-framework ServiceManagement"
  "${sparkle_SOURCE_DIR}/Sparkle.framework"
)

# Finder and the permission window share the Linux desktop icon.
set(icon_svg "${PROJECT_SOURCE_DIR}/packaging/turin.svg")
set(icon_script "${PROJECT_SOURCE_DIR}/scripts/macos/app-icon.sh")
set(icon "${CMAKE_CURRENT_BINARY_DIR}/Turin.icns")
set(mark "${CMAKE_CURRENT_BINARY_DIR}/Turin.iconset/icon_128x128.png")
add_custom_command(
  OUTPUT "${icon}" "${mark}"
  COMMAND /bin/bash "${icon_script}" "${icon_svg}" "${CMAKE_CURRENT_BINARY_DIR}"
  DEPENDS "${icon_svg}" "${icon_script}"
  VERBATIM
)
set_source_files_properties("${icon}" PROPERTIES MACOSX_PACKAGE_LOCATION Resources)

qt_add_executable(Turin MACOSX_BUNDLE
  "${icon}"
  app/app-host.hpp
  app/app-host.mm
  app/main.mm
  app/video-host.cpp
  app/video-host.hpp
)
qt_add_resources(Turin onboarding PREFIX "/" BASE "${CMAKE_CURRENT_BINARY_DIR}" FILES "${mark}")
set_target_properties(Turin PROPERTIES
  MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/Info.plist.in"
  # Where macdeployqt puts Qt's frameworks.
  INSTALL_RPATH "@executable_path/../Frameworks"
)
target_compile_options(Turin PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(Turin PRIVATE
  turin-mac-ui
  omasnap-core
  Qt6::Core
  Qt6::Gui
  Qt6::Widgets
  Qt6::Network
  "-framework AppKit"
)

# Recording and the video editor, a program of its own so that screenshots never load what only it
# needs. Beside Turin in the bundle: macOS then takes the two for one app, with one set of
# permissions and one identity, and the FFmpeg it runs is there too (scripts/macos/ffmpeg.sh).
set_target_properties(turin-video PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/Turin.app/Contents/MacOS"
  INSTALL_RPATH "@executable_path/../Frameworks"
)
add_dependencies(turin-video Turin)

if(BUILD_TESTING)
  # The movie writer alone. It reads what it wrote with the ffmpeg and ffprobe on PATH.
  qt_add_executable(turin-movie-tests ../tests/mac-movie.mm)
  target_include_directories(turin-movie-tests PRIVATE "${PROJECT_SOURCE_DIR}/src/macos")
  target_link_libraries(turin-movie-tests PRIVATE turin-video-core Qt6::Test)
  add_test(NAME turin-movie-tests COMMAND turin-movie-tests)
endif()
