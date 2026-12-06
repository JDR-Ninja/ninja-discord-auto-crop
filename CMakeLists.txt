cmake_minimum_required(VERSION 3.28...3.30)

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/common/bootstrap.cmake" NO_POLICY_SCOPE)

project(${_name} VERSION ${_version})

# This plugin always needs the frontend API (dock registration, frontend events,
# scene-collection save/load callbacks) and Qt (the native dock widget).
option(ENABLE_FRONTEND_API "Use obs-frontend-api for UI functionality" ON)
option(ENABLE_QT "Use Qt functionality" ON)

include(compilerconfig)
include(defaults)
include(helpers)

add_library(${CMAKE_PROJECT_NAME} MODULE)

find_package(libobs REQUIRED)
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE OBS::libobs)

if(ENABLE_FRONTEND_API)
  find_package(obs-frontend-api REQUIRED)
  target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE OBS::obs-frontend-api)
else()
  message(FATAL_ERROR "ninja-discord-auto-crop requires ENABLE_FRONTEND_API=ON")
endif()

if(ENABLE_QT)
  find_package(Qt6 REQUIRED COMPONENTS Core Gui Widgets)
  target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE Qt6::Core Qt6::Gui Qt6::Widgets)
  target_compile_options(
    ${CMAKE_PROJECT_NAME}
    PRIVATE $<$<CXX_COMPILER_ID:Clang,AppleClang>:-Wno-quoted-include-in-framework-header -Wno-comma>
  )
  set_target_properties(
    ${CMAKE_PROJECT_NAME}
    PROPERTIES AUTOMOC ON AUTOUIC ON AUTORCC ON
  )
else()
  message(FATAL_ERROR "ninja-discord-auto-crop requires ENABLE_QT=ON")
endif()

target_compile_features(${CMAKE_PROJECT_NAME} PRIVATE cxx_std_20)

if(OS_WINDOWS)
  target_compile_definitions(${CMAKE_PROJECT_NAME} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

target_sources(
  ${CMAKE_PROJECT_NAME}
  PRIVATE
    src/plugin-main.cpp
    src/plugin-config.cpp
    src/plugin-config.hpp
    src/plugin-types.hpp
    src/obs-raii.hpp
    src/frame-capture.cpp
    src/frame-capture.hpp
    src/tile-detector.cpp
    src/tile-detector.hpp
    src/layout-stabilizer.cpp
    src/layout-stabilizer.hpp
    src/participant-tracker.cpp
    src/participant-tracker.hpp
    src/source-renderer.cpp
    src/source-renderer.hpp
    src/discord-analysis-manager.cpp
    src/discord-analysis-manager.hpp
    src/participant-source.cpp
    src/participant-source.hpp
    src/plugin-dock.cpp
    src/plugin-dock.hpp
)

set_target_properties_plugin(${CMAKE_PROJECT_NAME} PROPERTIES OUTPUT_NAME ${_name})

# OBS 33+ reads <plugin>/data/manifest.json (optional) for the Plugin Manager: id, version, description.
# Generated so the version always follows buildspec.json.
configure_file(cmake/common/resources/manifest.json.in "${CMAKE_CURRENT_BINARY_DIR}/manifest.json" @ONLY)
target_add_resource(${CMAKE_PROJECT_NAME} "${CMAKE_CURRENT_BINARY_DIR}/manifest.json")
