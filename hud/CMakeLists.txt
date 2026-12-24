cmake_minimum_required(VERSION 3.20)
project(fastface-hud LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

find_package(Qt6 REQUIRED COMPONENTS Core DBus Gui Network Qml Quick)
find_package(LayerShellQt REQUIRED)
find_package(KF6GlobalAccel REQUIRED)

add_executable(fastface-hud
    main.cpp
    presence_watch.cpp
    presence_watch.h
    hud.qrc
)

target_link_libraries(fastface-hud PRIVATE
    Qt6::Core
    Qt6::DBus
    Qt6::Gui
    Qt6::Network
    Qt6::Qml
    Qt6::Quick
    LayerShellQt::Interface
    KF6::GlobalAccel
)

# Camera warm-up (wake_watch, display_watch)
find_package(PkgConfig REQUIRED)
pkg_check_modules(WaylandClient REQUIRED IMPORTED_TARGET wayland-client)
pkg_get_variable(WAYLAND_SCANNER wayland-scanner wayland_scanner)
set(DPMS_XML ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/dpms.xml)
set(IDLE_XML ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/ext-idle-notify-v1.xml)
set(WATCH_PROTOCOLS dpms-client-protocol.h dpms-protocol.c
    ext-idle-notify-client-protocol.h ext-idle-notify-protocol.c)
add_custom_command(OUTPUT ${WATCH_PROTOCOLS}
    COMMAND ${WAYLAND_SCANNER} client-header ${DPMS_XML} dpms-client-protocol.h
    COMMAND ${WAYLAND_SCANNER} private-code ${DPMS_XML} dpms-protocol.c
    COMMAND ${WAYLAND_SCANNER} client-header ${IDLE_XML} ext-idle-notify-client-protocol.h
    COMMAND ${WAYLAND_SCANNER} private-code ${IDLE_XML} ext-idle-notify-protocol.c
    DEPENDS ${DPMS_XML} ${IDLE_XML})
list(TRANSFORM WATCH_PROTOCOLS PREPEND ${CMAKE_CURRENT_BINARY_DIR}/)
target_sources(fastface-hud PRIVATE
    display_watch.cpp display_watch.h wake_watch.cpp wake_watch.h
    ${WATCH_PROTOCOLS})
target_include_directories(fastface-hud PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
target_link_libraries(fastface-hud PRIVATE PkgConfig::WaylandClient)

install(TARGETS fastface-hud DESTINATION bin)
