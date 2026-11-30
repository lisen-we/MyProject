QT += core gui widgets network
CONFIG += c++11
TEMPLATE = app
TARGET = LinuxChatRoomQtClient

win32-msvc*:QMAKE_CXXFLAGS += /utf-8

SOURCES += main.cpp LoginPage.cpp SendClientMessage.cpp HandleServerMessage.cpp ChatRoomMainWindow.cpp SelfInformation.cpp
HEADERS += LoginPage.h SendClientMessage.h HandleServerMessage.h ChatRoomMainWindow.h SelfInformation.h
FORMS += LoginPage.ui ChatRoomMainWindow.ui
RESOURCES += ChatRoomResources.qrc
