cmake_minimum_required(VERSION 3.5)

project(audio_log_util)

set(audio_log_util_includes
    inc/)

include_directories(${audio_log_util_includes})

set(audio_log_util_SOURCE
    src/audio_log_util.c)

add_library(audio_log_util SHARED ${audio_log_util_SOURCE})
target_link_libraries(audio_log_util PUBLIC glib-2.0)

if(ENABLE_QLF)
    find_path(QLF_CLIENT_INCLUDE_DIR
        NAMES qlf_client.h)
    find_library(QLF_CLIENT_LIB
        NAMES qlf-client)

    if(NOT QLF_CLIENT_INCLUDE_DIR OR NOT QLF_CLIENT_LIB)
        message(FATAL_ERROR
            "ENABLE_QLF requires qlf_client.h and libqlf-client")
    endif()

    target_compile_definitions(audio_log_util PRIVATE ENABLE_QLF)
    target_include_directories(audio_log_util PRIVATE
        ${QLF_CLIENT_INCLUDE_DIR})
    target_link_libraries(audio_log_util PRIVATE ${QLF_CLIENT_LIB})
endif()

set_target_properties(audio_log_util PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)

install(TARGETS audio_log_util LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}")
install(DIRECTORY ${audio_log_util_includes} DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
install(FILES ar_log_config DESTINATION "${CMAKE_INSTALL_SYSCONFDIR}")
