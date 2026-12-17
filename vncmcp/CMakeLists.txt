if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  message(FATAL_ERROR "cmake must be invoked with the top level directory")
endif()

# vnc-mcp is a Model Context Protocol server that drives and observes remote
# desktops over RFB, reusing the viewer's connection code. It needs FLTK, which
# is what BUILD_VIEWER guarantees, plus libpng for the screenshots it hands back
# to the agent.
find_package(PNG)
if(NOT PNG_FOUND)
  message(WARNING "libpng NOT found. vnc-mcp disabled.")
  return()
endif()

if(NOT EXISTS ${CMAKE_SOURCE_DIR}/3rdparty/cpp-mcp/include/mcp_server.h)
  message(WARNING "The cpp-mcp submodule is missing. vnc-mcp disabled.\n"
                  "Run: git submodule update --init --recursive")
  return()
endif()

# cpp-mcp is written against C++17, and its own CMakeLists unconditionally adds
# its examples and sets global options, so its sources are built here instead of
# with add_subdirectory(). Only the server side is needed; the two client
# translation units would drag in HTTP client code nothing here uses.
#
# Everything in this directory after this point is compiled as C++17. The last
# -std wins, so appending it to the inherited flags is enough, and scoping it to
# this directory keeps the rest of TigerVNC on C++11.
if(MSVC)
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} /std:c++17")
else()
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -std=gnu++17")
endif()

set(MCP_MAX_SESSIONS 10 CACHE STRING
    "Maximum concurrent MCP sessions (0 = unlimited)")
set(MCP_SESSION_TIMEOUT 30 CACHE STRING
    "Inactive MCP session timeout in seconds (0 = disabled)")

find_package(Threads REQUIRED)

add_library(mcp STATIC
  ${CMAKE_SOURCE_DIR}/3rdparty/cpp-mcp/src/mcp_message.cpp
  ${CMAKE_SOURCE_DIR}/3rdparty/cpp-mcp/src/mcp_resource.cpp
  ${CMAKE_SOURCE_DIR}/3rdparty/cpp-mcp/src/mcp_server.cpp
  ${CMAKE_SOURCE_DIR}/3rdparty/cpp-mcp/src/mcp_tool.cpp
)

target_include_directories(mcp SYSTEM PUBLIC
  ${CMAKE_SOURCE_DIR}/3rdparty/cpp-mcp/include
  ${CMAKE_SOURCE_DIR}/3rdparty/cpp-mcp/common
)

target_compile_definitions(mcp PUBLIC
  MCP_MAX_SESSIONS=${MCP_MAX_SESSIONS}
  MCP_SESSION_TIMEOUT=${MCP_SESSION_TIMEOUT}
)

# Vendor code is not held to TigerVNC's warning set, and httplib in particular
# produces a wall of them.
if(NOT MSVC)
  target_compile_options(mcp PRIVATE -w)
endif()

target_link_libraries(mcp PUBLIC Threads::Threads)

add_executable(vnc-mcp
  ActivityLog.cxx
  Image.cxx
  Keysyms.cxx
  MonitorWindow.cxx
  Session.cxx
  SessionManager.cxx
  Tools.cxx
  X11Probe.cxx
  main.cxx
)

target_include_directories(vnc-mcp SYSTEM PRIVATE ${FLTK_INCLUDE_DIR})
target_include_directories(vnc-mcp SYSTEM PRIVATE ${PNG_INCLUDE_DIRS})

target_link_libraries(vnc-mcp PRIVATE rfbclient rfb network rdr core mcp)
target_link_libraries(vnc-mcp PRIVATE ${FLTK_LIBRARIES})
target_link_libraries(vnc-mcp PRIVATE ${PNG_LIBRARIES})

if(UNIX AND NOT APPLE)
  # main.cxx asks X directly whether the display can be reached, because FLTK
  # treats that failure as fatal, and FLTK needs these libs anyway.
  target_include_directories(vnc-mcp SYSTEM PRIVATE ${X11_INCLUDE_DIR})

  if(X11_X11_LIB)
    target_link_libraries(vnc-mcp PRIVATE ${X11_X11_LIB})
  endif()
  if(X11_Xext_LIB)
    target_link_libraries(vnc-mcp PRIVATE ${X11_Xext_LIB})
  endif()
  if(X11_Xfixes_LIB)
    target_link_libraries(vnc-mcp PRIVATE ${X11_Xfixes_LIB})
  endif()
  if(X11_Xcursor_LIB)
    target_link_libraries(vnc-mcp PRIVATE ${X11_Xcursor_LIB})
  endif()
  if(X11_Xrender_LIB)
    target_link_libraries(vnc-mcp PRIVATE ${X11_Xrender_LIB})
  endif()
  if(X11_Xft_LIB)
    target_link_libraries(vnc-mcp PRIVATE ${X11_Xft_LIB})
  endif()
endif()

if(NOT MSVC)
  target_link_libraries(vnc-mcp PRIVATE m)
endif()

install(TARGETS vnc-mcp DESTINATION ${CMAKE_INSTALL_FULL_BINDIR})
