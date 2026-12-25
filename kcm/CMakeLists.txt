cmake_minimum_required(VERSION 3.22)
project(kcm_fastface VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)

set(QT_MIN_VERSION "6.5.0")
set(KF6_MIN_VERSION "6.0.0")

find_package(ECM ${KF6_MIN_VERSION} REQUIRED NO_MODULE)
set(CMAKE_MODULE_PATH ${ECM_MODULE_PATH})

include(KDEInstallDirs)
include(KDECMakeSettings)
include(KDECompilerSettings NO_POLICY_SCOPE)

find_package(Qt6 ${QT_MIN_VERSION} CONFIG REQUIRED COMPONENTS
    Core
    Network
    Qml
    Quick
)

find_package(KF6 ${KF6_MIN_VERSION} REQUIRED COMPONENTS
    CoreAddons
    I18n
    KCMUtils
)

add_definitions(-DTRANSLATION_DOMAIN="kcm_fastface")

kcmutils_add_qml_kcm(kcm_fastface
    SOURCES
        kcm_fastface.cpp
        kcm_fastface.h
)

target_link_libraries(kcm_fastface
    PRIVATE
        Qt6::Core
        Qt6::Network
        Qt6::Qml
        Qt6::Quick
        KF6::CoreAddons
        KF6::I18n
        KF6::KCMUtils
        KF6::KCMUtilsQuick
)

# The icon in the System Settings menu
install(FILES fastface.svg DESTINATION ${KDE_INSTALL_ICONDIR}/hicolor/scalable/apps)
