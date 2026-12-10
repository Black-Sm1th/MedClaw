QT += core gui network websockets sql testlib
CONFIG += c++17 console testcase
CONFIG -= app_bundle
TEMPLATE = app
TARGET = gateway-client-recovery-test
# The production client detects an installed layout by the executable's directory.
DESTDIR = $$OUT_PWD/client
INCLUDEPATH += ..
SOURCES += gateway-client-recovery-test.cpp \
    ../gateway_client.cpp \
    ../ws_config.cpp \
    ../ws_session.cpp \
    ../ws_skill.cpp \
    ../ws_tools.cpp \
    ../ws_scheduled_task.cpp \
    ../session_reader.cpp \
    ../ed25519_local.cpp
HEADERS += ../gateway_client.h ../session_reader.h ../gateway_recovery_probe.h
win32:LIBS += -lShell32
msvc: QMAKE_CXXFLAGS += /utf-8
