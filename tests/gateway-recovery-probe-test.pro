QT += core network testlib
CONFIG += c++17 console testcase
CONFIG -= app_bundle
TEMPLATE = app
TARGET = gateway-recovery-probe-test
SOURCES += gateway-recovery-probe-test.cpp
HEADERS += ../gateway_recovery_probe.h
msvc: QMAKE_CXXFLAGS += /utf-8
