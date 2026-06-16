cmake_minimum_required(VERSION 3.5)

project(audio_service)

find_package(PkgConfig)
pkg_check_modules (GLIB2 glib-2.0>=2.10)
find_package(PkgConfig REQUIRED)
    pkg_check_modules(DBUS dbus-1>=1.4.12)
include_directories(${GLIB2_INCLUDE_DIRS} ${DBUS_INCLUDE_DIRS})
link_directories(${GLIB2_LIBRARIES} ${DBUS_LIBRARIES})
set(LIBS ${LIBS} ${GLIB2_LIBRARIES} ${DBUS_LIBRARIES})

option(ENABLE_AR_SUBPROCESS "Enable AR Subprocess feature" OFF)

add_definitions(-D_GNU_SOURCE)

set(audio_service_includes
    inc/
    ../audio_driver/ar_service_utils/inc/)

include_directories(${audio_service_includes})
include_directories(${CMAKE_SYSROOT}/usr/include)

set(audio_service_SOURCE
    src/audio_stubs.c
    src/coreinit.c
    src/device_sg.c
    src/ar_lpm.c
    src/main.c)

if(ENABLE_AR_SUBPROCESS)
    list(APPEND audio_service_SOURCE
        src/ar_child_process_client.c
        src/ar_child_process_server.c)
    add_definitions(-DAR_SUBPROCESS)
endif()

if("${ENABLE_TARGET}" STREQUAL "sa8775" OR "${ENABLE_TARGET}" STREQUAL "gen5" OR "${ENABLE_TARGET}" STREQUAL "sa8797")
    add_definitions(-DENABLE_MDF)
endif()

# QLF (Qualcomm Logging Framework) ring-buffer dump support.
# Enabled when ENABLE_QLF is set (e.g. -DENABLE_QLF=1 or target-specific).
option(ENABLE_QLF "Enable QLF ring-buffer diagnostic support" OFF)
if(ENABLE_QLF)
    add_definitions(-DENABLE_QLF)
    list(APPEND audio_service_SOURCE src/ar_qlf_diag.c)
    message(STATUS "audio_service: ENABLE_QLF is ON — building QLF diagnostic wrapper")

    # AR_QLF_VERBOSITY_LEVEL_OVERRIDE allows the default QLF verbosity to be
    # set at build time without editing ar_qlf_diag.c.
    # Usage:   cmake -DENABLE_QLF=1 -DAR_QLF_VERBOSITY_LEVEL_OVERRIDE=LOG_ERR .
    # Valid values: LOG_EMERG LOG_ALERT LOG_CRIT LOG_ERR LOG_WARNING LOG_NOTICE
    #               LOG_INFO LOG_DEBUG  (syslog.h priority constants)
    # When not set, ar_qlf_diag.c defaults to LOG_DEBUG for all build types.
    # Set this to LOG_ERR explicitly for production/release images.
    set(AR_QLF_VERBOSITY_LEVEL_OVERRIDE "" CACHE STRING
        "Override default QLF verbosity level (e.g. LOG_ERR for production)")
    if(NOT "${AR_QLF_VERBOSITY_LEVEL_OVERRIDE}" STREQUAL "")
        add_definitions(-DAR_QLF_VERBOSITY_LEVEL_OVERRIDE=${AR_QLF_VERBOSITY_LEVEL_OVERRIDE})
        message(STATUS
            "audio_service: AR_QLF_VERBOSITY_LEVEL overridden to ${AR_QLF_VERBOSITY_LEVEL_OVERRIDE}")
    endif()
endif()

add_executable(audio_service ${audio_service_SOURCE})

target_link_libraries(audio_service PRIVATE pthread dl glib-2.0 rt)
target_link_libraries(audio_service PRIVATE audio_log_util ${LIBS})
target_link_libraries(audio_service PRIVATE agmserverwrapper ar_service_utils)
target_link_libraries(audio_service PRIVATE AudioDeviceManager)
target_link_libraries(audio_service PRIVATE glink_client pil-client ar_dev_plugin)
target_link_libraries(audio_service PRIVATE systemd)
target_link_libraries(audio_service PRIVATE agm)
target_link_libraries(audio_service PRIVATE tinyalsa agmmixer)
target_link_libraries(audio_service PRIVATE pm-client)

## Needed when below libs are statically linked
target_link_libraries(audio_service PRIVATE ar-gsl)

if(ENABLE_AR_SUBPROCESS)
    target_link_libraries(audio_service PRIVATE ar-util)
endif()

# Link QLF client static library when QLF support is enabled.
if(ENABLE_QLF)
    find_path(QLF_CLIENT_INCLUDE_DIR NAMES qlf_client.h)
    if(QLF_CLIENT_INCLUDE_DIR)
        target_include_directories(audio_service PRIVATE ${QLF_CLIENT_INCLUDE_DIR})
        message(STATUS "audio_service: found qlf_client.h in ${QLF_CLIENT_INCLUDE_DIR}")
    else()
        message(FATAL_ERROR "ENABLE_QLF is set but qlf_client.h was not found")
    endif()

    find_library(QLF_CLIENT_LIB NAMES qlf-client)
    if(QLF_CLIENT_LIB)
        target_link_libraries(audio_service PRIVATE ${QLF_CLIENT_LIB})
        message(STATUS "audio_service: linking QLF client library: ${QLF_CLIENT_LIB}")
    else()
        message(FATAL_ERROR "ENABLE_QLF is set but qlf_client.h was not found")
    endif()
endif()

install(TARGETS audio_service RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
install(DIRECTORY ${audio_service_includes} DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
