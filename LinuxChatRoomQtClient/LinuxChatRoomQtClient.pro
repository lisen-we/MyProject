QT += core gui widgets network
CONFIG += c++11
TEMPLATE = app
TARGET = LinuxChatRoomQtClient

win32-msvc*:QMAKE_CXXFLAGS += /utf-8

SOURCES += main.cpp LoginPage.cpp ClientMessage.cpp ServerMessage.cpp ChatRoomMainWindow.cpp SelfInformation.cpp
HEADERS += LoginPage.h ClientMessage.h ServerMessage.h ChatRoomMainWindow.h SelfInformation.h
FORMS += LoginPage.ui ChatRoomMainWindow.ui
RESOURCES += ChatRoomResources.qrc
