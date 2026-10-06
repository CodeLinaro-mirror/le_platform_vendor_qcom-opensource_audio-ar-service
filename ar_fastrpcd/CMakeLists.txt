cmake_minimum_required(VERSION 3.5)

project(ar_fastrpcd)

add_compile_options(-Werror)

set(ar_fastrpcd_includes inc/)
include(GNUInstallDirs)
include_directories(${ar_fastrpcd_includes})

set(ar_fastrpcd_SOURCE
    src/ar_fastrpcd.c)
add_definitions(-D_GNU_SOURCE)

add_executable(ar_fastrpcd ${ar_fastrpcd_SOURCE})

target_link_libraries(ar_fastrpcd PRIVATE fastrpc ssr-client)
target_link_libraries(ar_fastrpcd PRIVATE pthread)
target_link_libraries(ar_fastrpcd PRIVATE systemd)

install(TARGETS ar_fastrpcd RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
install(DIRECTORY ${ar_fastrpcd_includes} DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
