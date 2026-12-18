cmake_minimum_required(VERSION 3.16)

project(AiReseller VERSION 0.1 LANGUAGES CXX)

set(CMAKE_AUTOUIC ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(QT NAMES Qt6 Qt5 REQUIRED COMPONENTS Core Widgets Sql)
find_package(Qt${QT_VERSION_MAJOR} REQUIRED COMPONENTS Core Widgets Sql)

set(PROJECT_SOURCES
    main.cpp
    mainwindow.h
    mainwindow.cpp
    db/databasemanager.h
    db/databasemanager.cpp
    db/inventoryrepo.h
    db/inventoryrepo.cpp
    db/orderimporter.h
    db/orderimporter.cpp
    db/financerepo.h
    db/financerepo.cpp
    ui/uihelpers.h
    ui/uihelpers.cpp
)

if(${QT_VERSION_MAJOR} GREATER_EQUAL 6)
    qt_add_executable(AiReseller
        MANUAL_FINALIZATION
        ${PROJECT_SOURCES}
    )
else()
    add_executable(AiReseller ${PROJECT_SOURCES})
endif()

target_include_directories(AiReseller PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

target_link_libraries(AiReseller PRIVATE
    Qt${QT_VERSION_MAJOR}::Core
    Qt${QT_VERSION_MAJOR}::Widgets
    Qt${QT_VERSION_MAJOR}::Sql
)

set_target_properties(AiReseller PROPERTIES
    MACOSX_BUNDLE TRUE
    WIN32_EXECUTABLE TRUE
)

include(GNUInstallDirs)
install(TARGETS AiReseller
    BUNDLE DESTINATION .
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)

if(QT_VERSION_MAJOR EQUAL 6)
    qt_finalize_executable(AiReseller)
endif()
