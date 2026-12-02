cmake_minimum_required(VERSION 3.20)
project(GoXLRDevices CXX OBJCXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_OSX_DEPLOYMENT_TARGET 13.0)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

set(CODESIGN_ID "-" CACHE STRING "Code signing identity (- for ad-hoc)")
set(GOXLR_DEVICES_VERSION "1.0.0")

# Reverse-DNS prefix for every identifier: device UIDs, bundle IDs, the
# LaunchAgent label and the log subsystem. Changing it makes macOS treat the
# devices as new ones and ask for microphone permission again.
set(GOXLR_DEVICES_ID "org.goxlr-devices" CACHE STRING "Identifier prefix")
add_compile_definitions(GOXLR_DEVICES_ID="${GOXLR_DEVICES_ID}")

# libASPL, built as a static library from the vendored source.
include(ExternalProject)
ExternalProject_Add(libASPL
  SOURCE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/libASPL
  BINARY_DIR ${CMAKE_CURRENT_BINARY_DIR}/libASPL-build
  INSTALL_DIR ${CMAKE_CURRENT_BINARY_DIR}/libASPL-prefix
  CMAKE_ARGS
    -DCMAKE_INSTALL_PREFIX=<INSTALL_DIR>
    -DCMAKE_BUILD_TYPE=Release
    -DCMAKE_OSX_DEPLOYMENT_TARGET=${CMAKE_OSX_DEPLOYMENT_TARGET}
    -DBUILD_TESTING=OFF
  BUILD_BYPRODUCTS ${CMAKE_CURRENT_BINARY_DIR}/libASPL-prefix/lib/libASPL.a
  LOG_CONFIGURE YES
  LOG_BUILD YES
  LOG_INSTALL YES
)

# Audio server plug-in: GoXLRDevices.driver
add_library(GoXLRDevices MODULE driver/Driver.cpp)
add_dependencies(GoXLRDevices libASPL)
target_include_directories(GoXLRDevices PRIVATE common ${CMAKE_CURRENT_BINARY_DIR}/libASPL-prefix/include)
target_link_libraries(GoXLRDevices PRIVATE
  ${CMAKE_CURRENT_BINARY_DIR}/libASPL-prefix/lib/libASPL.a
  "-framework CoreFoundation"
  "-framework CoreAudio")
set_target_properties(GoXLRDevices PROPERTIES
  BUNDLE TRUE
  BUNDLE_EXTENSION driver
  PREFIX ""
  SUFFIX ""
  MACOSX_BUNDLE_INFO_PLIST ${CMAKE_CURRENT_SOURCE_DIR}/resources/Driver-Info.plist.in
  MACOSX_BUNDLE_GUI_IDENTIFIER ${GOXLR_DEVICES_ID}.driver
  MACOSX_BUNDLE_BUNDLE_VERSION ${GOXLR_DEVICES_VERSION}
  MACOSX_BUNDLE_SHORT_VERSION_STRING ${GOXLR_DEVICES_VERSION})

# Helper app: GoXLR Devices Helper.app (an app bundle so it can hold
# microphone permission).
add_executable(GoXLRDevicesHelper MACOSX_BUNDLE helper/main.cpp helper/Permission.mm)
target_include_directories(GoXLRDevicesHelper PRIVATE common)
target_link_libraries(GoXLRDevicesHelper PRIVATE
  "-framework SystemConfiguration"
  "-framework AVFoundation"
  "-framework Foundation"
  "-framework CoreFoundation"
  "-framework CoreAudio")
set_target_properties(GoXLRDevicesHelper PROPERTIES
  OUTPUT_NAME "GoXLR Devices Helper"
  MACOSX_BUNDLE_INFO_PLIST ${CMAKE_CURRENT_SOURCE_DIR}/resources/Helper-Info.plist.in
  MACOSX_BUNDLE_GUI_IDENTIFIER ${GOXLR_DEVICES_ID}.helper
  MACOSX_BUNDLE_BUNDLE_VERSION ${GOXLR_DEVICES_VERSION}
  MACOSX_BUNDLE_SHORT_VERSION_STRING ${GOXLR_DEVICES_VERSION})

add_custom_command(TARGET GoXLRDevices POST_BUILD
  COMMAND codesign --force --timestamp=none -s "${CODESIGN_ID}"
    "$<TARGET_BUNDLE_DIR:GoXLRDevices>"
  VERBATIM)

add_custom_command(TARGET GoXLRDevicesHelper POST_BUILD
  COMMAND codesign --force --timestamp=none --options runtime
    --entitlements ${CMAKE_CURRENT_SOURCE_DIR}/resources/Helper.entitlements
    -s "${CODESIGN_ID}" "$<TARGET_BUNDLE_DIR:GoXLRDevicesHelper>"
  VERBATIM)

# Diagnostic tool.
add_executable(probe tools/probe.cpp)
target_include_directories(probe PRIVATE common)
target_link_libraries(probe PRIVATE "-framework CoreFoundation" "-framework CoreAudio")
