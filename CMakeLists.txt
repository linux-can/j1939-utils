cmake_minimum_required(VERSION 3.5...3.10)

project(j1939-utils LANGUAGES C)

message(STATUS "CMake version: ${CMAKE_VERSION}")

include(GNUInstallDirs)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

if(CMAKE_EXPORT_COMPILE_COMMANDS STREQUAL "")
  set(CMAKE_EXPORT_COMPILE_COMMANDS ON CACHE BOOL "project default" FORCE)
endif()

# Add an option to enable treating warnings as errors
option(ENABLE_WERROR "Treat all compiler warnings as errors" OFF)
option(ENABLE_GPS "Enable GPS support" OFF)
option(BUILD_SHARED_LIBS "Build shared libraries" ON)

find_package(PkgConfig REQUIRED)
if(ENABLE_GPS)
  pkg_check_modules(GPS REQUIRED libgps)
endif()

if(ENABLE_WERROR)
  add_compile_options(-Werror)
endif()

add_definitions(-D_GNU_SOURCE)

set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wall -Wno-parentheses -Wsign-compare")
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -fno-strict-aliasing")
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -DSO_RXQ_OVFL=40")
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -DPF_CAN=29")
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -DAF_CAN=PF_CAN")
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -DN_SLCAN=17")
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -DSCM_TIMESTAMPING_OPT_STATS=54")
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -DCLOCK_TAI=11")
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -DSO_TXTIME=61")
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -DSCM_TXTIME=SO_TXTIME")

include_directories(.)
include_directories(./include)

add_executable(j1939-timedate-cli
  j1939_timedate/j1939_timedate_cli.c
)
target_link_libraries(j1939-timedate-cli
  PRIVATE can j1939
)
install(TARGETS j1939-timedate-cli DESTINATION ${CMAKE_INSTALL_BINDIR})

add_executable(j1939-timedate-srv
  j1939_timedate/j1939_timedate_srv.c
)
target_link_libraries(j1939-timedate-srv
  PRIVATE can j1939
)
install(TARGETS j1939-timedate-srv DESTINATION ${CMAKE_INSTALL_BINDIR})

if(ENABLE_GPS)
  add_executable(j1939-vehicle-position-srv
    j1939_vehicle_position/j1939_vehicle_position_srv.c
  )
  target_link_libraries(j1939-vehicle-position-srv
    PRIVATE can j1939 ${GPS_LIBRARIES}
  )
  install(TARGETS j1939-vehicle-position-srv DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()

add_library(isobusfs EXCLUDE_FROM_ALL
  isobusfs/isobusfs_cmn.c
  isobusfs/isobusfs_cmn_dh.c
)
set(PUBLIC_HEADER_ISOBUSFS
  isobusfs/isobusfs_cmn.h
  isobusfs/isobusfs_cmn_cm.h
)
set_target_properties(isobusfs PROPERTIES
  PUBLIC_HEADER "${PUBLIC_HEADER_ISOBUSFS}"
  SOVERSION 0
)
install(TARGETS isobusfs
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  PUBLIC_HEADER DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)

add_executable(isobusfs-cli
  isobusfs/isobusfs_cli.c
  isobusfs/isobusfs_cli_cm.c
  isobusfs/isobusfs_cli_dh.c
  isobusfs/isobusfs_cli_fa.c
  isobusfs/isobusfs_cli_selftests.c
  isobusfs/isobusfs_cli_int.c
)
target_link_libraries(isobusfs-cli
  PRIVATE isobusfs can j1939
)
install(TARGETS isobusfs-cli DESTINATION ${CMAKE_INSTALL_BINDIR})

add_executable(isobusfs-srv
  isobusfs/isobusfs_srv.c
  isobusfs/isobusfs_srv_cm.c
  isobusfs/isobusfs_srv_cm_fss.c
  isobusfs/isobusfs_srv_dh.c
  isobusfs/isobusfs_srv_fa.c
  isobusfs/isobusfs_srv_fh.c
  isobusfs/isobusfs_srv_vh.c
)
target_link_libraries(isobusfs-srv
  PRIVATE isobusfs can j1939
)
install(TARGETS isobusfs-srv DESTINATION ${CMAKE_INSTALL_BINDIR})

add_library(can STATIC EXCLUDE_FROM_ALL
  lib.c
)

add_library(j1939 STATIC EXCLUDE_FROM_ALL
  libj1939.c
)
target_link_libraries(j1939
  PRIVATE can
)

add_custom_target(uninstall
  "${CMAKE_COMMAND}" -P "${CMAKE_SOURCE_DIR}/cmake/make_uninstall.cmake"
  COMMENT "Add uninstall target"
)
