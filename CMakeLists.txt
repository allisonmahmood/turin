cmake_minimum_required(VERSION 3.24)
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" TURIN_VERSION LIMIT_COUNT 1)
if(CMAKE_HOST_APPLE)
  # Apple silicon on macOS 15 or later. Set before project() so the
  # toolchain is configured for them.
  set(CMAKE_OSX_ARCHITECTURES arm64 CACHE STRING "")
  set(CMAKE_OSX_DEPLOYMENT_TARGET 15.0 CACHE STRING "")
endif()
project(turin VERSION ${TURIN_VERSION} LANGUAGES C CXX)
include(GNUInstallDirs)
include(CTest)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

if(APPLE)
  enable_language(OBJCXX)
  set(CMAKE_OBJCXX_STANDARD 23)
  set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)
  add_compile_options($<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>)
endif()

find_package(Qt6 6.8 REQUIRED COMPONENTS
  Concurrent Core Gui Widgets Qml Quick QuickControls2 Multimedia Network Test)
# The desktop layer snap/ links: the directory under snap/src/platform.
if(APPLE)
  set(TURIN_PLATFORM macos)
else()
  set(TURIN_PLATFORM hyprland)
  find_package(Qt6 6.8 REQUIRED COMPONENTS DBus OpenGL)
  # The capture overlay and the recording chrome are layer-shell surfaces.
  find_package(LayerShellQt REQUIRED)
  # Runs the model that finds the person in camera frames (src/person-model.cpp).
  find_path(ONNXRUNTIME_INCLUDE_DIR onnxruntime_cxx_api.h PATH_SUFFIXES onnxruntime REQUIRED)
endif()

# Contracts between the capture overlay and the video process.
add_library(turin-ipc STATIC
  src/record-request.cpp src/record-request.h
  src/sessions.cpp src/sessions.h
  src/unix-socket.cpp src/unix-socket.h
  src/video-ipc.cpp src/video-ipc.h
)
target_include_directories(turin-ipc PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_features(turin-ipc PUBLIC cxx_std_23)
target_link_libraries(turin-ipc PUBLIC Qt6::Core)

# Capture overlay, screenshot editor, previews and pins, derived from Omasnap.
add_subdirectory(snap)

# The video editor: recording, edit model, timeline and exports.
add_library(turin-video-core STATIC
  src/backend.cpp src/backend.h
  src/background-blur.cpp src/background-blur.h
  src/child-process.cpp src/child-process.h
  src/chrome-items.cpp src/chrome-items.h
  src/export-gpu.h
  src/export-stages.cpp src/export-stages.h
  src/exporter.cpp src/exporter.h
  src/frames.h
  src/model.cpp src/model.h
  src/recorder.h
  src/recording-chrome.cpp src/recording-chrome.h
  src/recording-layout.cpp src/recording-layout.h
  src/theme.cpp src/theme.h
  src/video-icons.cpp src/video-icons.h
  src/video-owner.cpp src/video-owner.h
  src/video-server.cpp src/video-server.h
  src/video-stage.cpp src/video-stage.h
  src/waveforms.cpp src/waveforms.h
)
target_include_directories(turin-video-core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_features(turin-video-core PUBLIC cxx_std_23)
target_compile_options(turin-video-core PRIVATE -Wall -Wextra)
# omasnap-core supplies the recording chrome's theme and fonts.
target_link_libraries(turin-video-core PUBLIC turin-ipc omasnap-core
  Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Qml Qt6::Quick Qt6::QuickControls2
  Qt6::Multimedia Qt6::Network)
if(APPLE)
  target_sources(turin-video-core PRIVATE
    src/macos/app-channel.cpp src/macos/app-channel.h
    src/macos/capture-sources.h
    src/macos/export-gpu-metal.mm
    src/macos/live-sources.mm
    src/macos/movie-writer.h src/macos/movie-writer.mm
    src/macos/person-model.mm
    src/macos/recorder-macos.mm
    src/macos/synthetic-sources.mm
    src/macos/video-windows.h src/macos/video-windows.mm
  )
  target_include_directories(turin-video-core PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/macos")
  target_link_libraries(turin-video-core PUBLIC
    "-framework AppKit"
    "-framework AVFoundation"
    "-framework CoreMedia"
    "-framework CoreVideo"
    "-framework Metal"
    "-framework ScreenCaptureKit"
    "-framework Vision"
  )
else()
  target_sources(turin-video-core PRIVATE
    src/export-gl.cpp src/export-gl.h
    src/export-gpu.cpp
    src/person-model.cpp
    src/record-devices.cpp src/record-devices.h
    src/recorder.cpp
  )
  target_link_libraries(turin-video-core PUBLIC Qt6::DBus Qt6::OpenGL)
  target_include_directories(turin-video-core SYSTEM PRIVATE "${ONNXRUNTIME_INCLUDE_DIR}")
endif()

set(TURIN_VIDEO_RESOURCES resources.qrc)
if(NOT APPLE)
  # The capture worker and the model that finds the person, which a Mac has its own of.
  list(APPEND TURIN_VIDEO_RESOURCES resources-linux.qrc)
endif()
qt_add_executable(turin-video
  src/video-main.cpp
  src/video-app.cpp src/video-app.h
  ${TURIN_VIDEO_RESOURCES}
)
target_compile_options(turin-video PRIVATE -Wall -Wextra)
target_link_libraries(turin-video PRIVATE turin-video-core omasnap-core)
# The QML import scan only links plugins into static Qt builds, and it would also
# read tests/notification-daemon.qml, a Quickshell file the app never loads.
set_target_properties(turin-video PROPERTIES QT_QML_MODULE_NO_IMPORT_SCAN TRUE)

if(BUILD_TESTING)
  qt_add_executable(turin-tests tests/integration.cpp ${TURIN_VIDEO_RESOURCES})
  target_link_libraries(turin-tests PRIVATE turin-video-core Qt6::Concurrent Qt6::Test)
  set_target_properties(turin-tests PROPERTIES QT_QML_MODULE_NO_IMPORT_SCAN TRUE)
endif()

# macOS packages the app instead: Turin.app, with turin-video inside.
if(APPLE)
  add_subdirectory(macos)
  return()
endif()

# The command and the screenshot side. It links none of the video editor's libraries: loading
# them took longer than everything else before the picker shows. turin-video, which has them,
# is a program of its own that turin turns into (src/main.cpp).
qt_add_executable(turin src/main.cpp)
target_compile_options(turin PRIVATE -Wall -Wextra)
target_link_libraries(turin PRIVATE omasnap-core)

install(TARGETS turin RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
# Where videoProgram() looks, next to the bin directory.
install(TARGETS turin-video RUNTIME DESTINATION lib/turin)
install(FILES packaging/turin.desktop DESTINATION "${CMAKE_INSTALL_DATADIR}/applications")
install(FILES packaging/turin.svg DESTINATION "${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps")
install(FILES LICENSE DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/turin")
install(FILES snap/LICENSE DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/turin" RENAME Omasnap-LICENSE)
install(FILES snap/assets/OFL.txt DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/turin" RENAME Neucha-OFL.txt)
install(FILES models/LICENSE DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/turin" RENAME person-model-Apache-2.0.txt)
install(FILES snap/assets/JetBrainsMono-OFL.txt snap/assets/Inter-OFL.txt snap/assets/Lucide-ISC.txt
  DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/turin")
