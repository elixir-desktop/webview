cmake_minimum_required(VERSION 3.16)
project(DesktopWebView LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(EDW_GTK "AUTO" CACHE STRING "GTK backend: AUTO, 3, or 4")

find_package(PkgConfig REQUIRED)

if(EDW_GTK STREQUAL "4")
  pkg_check_modules(GTK_DEPS REQUIRED IMPORTED_TARGET gtk4 webkitgtk-6.0)
  set(EDW_GTK_DEF EDW_GTK4=1)
elseif(EDW_GTK STREQUAL "3")
  pkg_check_modules(GTK3 REQUIRED IMPORTED_TARGET gtk+-3.0)
  pkg_check_modules(WEBKIT41 QUIET IMPORTED_TARGET webkit2gtk-4.1)
  if(WEBKIT41_FOUND)
    set(WEBKIT_TARGET PkgConfig::WEBKIT41)
  else()
    pkg_check_modules(WEBKIT40 REQUIRED IMPORTED_TARGET webkit2gtk-4.0)
    set(WEBKIT_TARGET PkgConfig::WEBKIT40)
  endif()
  set(GTK_TARGET PkgConfig::GTK3)
  set(EDW_GTK_DEF EDW_GTK3=1)
else()
  pkg_check_modules(GTK4 QUIET IMPORTED_TARGET gtk4)
  pkg_check_modules(WEBKIT6 QUIET IMPORTED_TARGET webkitgtk-6.0)
  if(GTK4_FOUND AND WEBKIT6_FOUND)
    set(GTK_TARGET PkgConfig::GTK4)
    set(WEBKIT_TARGET PkgConfig::WEBKIT6)
    set(EDW_GTK_DEF EDW_GTK4=1)
  else()
    pkg_check_modules(GTK3 REQUIRED IMPORTED_TARGET gtk+-3.0)
    pkg_check_modules(WEBKIT41 QUIET IMPORTED_TARGET webkit2gtk-4.1)
    if(WEBKIT41_FOUND)
      set(WEBKIT_TARGET PkgConfig::WEBKIT41)
    else()
      pkg_check_modules(WEBKIT40 REQUIRED IMPORTED_TARGET webkit2gtk-4.0)
      set(WEBKIT_TARGET PkgConfig::WEBKIT40)
    endif()
    set(GTK_TARGET PkgConfig::GTK3)
    set(EDW_GTK_DEF EDW_GTK3=1)
  endif()
endif()

pkg_check_modules(COMMON_DEPS REQUIRED IMPORTED_TARGET
  libnotify
  json-glib-1.0
  gio-2.0
  gdk-pixbuf-2.0
)

add_executable(DesktopWebView
  src/main.cpp
  src/config.cpp
  src/json_util.cpp
  src/rpc_server.cpp
  src/web_window.cpp
  src/sni_tray.cpp
  src/host_controller.cpp
  src/beam_cli.cpp
  src/instance_lock.cpp
)

find_package(Threads REQUIRED)
target_compile_definitions(DesktopWebView PRIVATE ${EDW_GTK_DEF})
target_include_directories(DesktopWebView PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
if(DEFINED GTK_DEPS_FOUND)
  target_link_libraries(DesktopWebView PRIVATE PkgConfig::GTK_DEPS PkgConfig::COMMON_DEPS Threads::Threads)
else()
  target_link_libraries(DesktopWebView PRIVATE ${GTK_TARGET} ${WEBKIT_TARGET} PkgConfig::COMMON_DEPS Threads::Threads)
endif()

install(TARGETS DesktopWebView RUNTIME DESTINATION bin)
