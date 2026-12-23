cmake_minimum_required(VERSION 3.20)
project(fastface-hud LANGUAGES CXX)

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

install(TARGETS fastface-hud DESTINATION bin)
