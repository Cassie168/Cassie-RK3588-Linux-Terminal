QT += core gui

greaterThan(QT_MAJOR_VERSION, 4): QT += widgets

CONFIG += c++17
QMAKE_CXXFLAGS += -Wall -Wextra

SOURCES += \
    main.cpp \
    mainwindow.cpp \
    rgaworker.cpp \
    snapshotworker.cpp \
    videodisplaywidget.cpp \
    videodevice.cpp \
    videoworker.cpp

HEADERS += \
    mainwindow.h \
    rgaworker.h \
    snapshotworker.h \
    videodisplaywidget.h \
    videodevice.h \
    videoworker.h

FORMS += \
    mainwindow.ui

# qmake 默认安装路径。
qnx: target.path = /tmp/$${TARGET}/bin
else: unix:!android: target.path = /opt/$${TARGET}/bin
!isEmpty(target.path): INSTALLS += target

LIBS += -ldrm

# 可通过 qmake 参数或环境变量覆盖目标 sysroot 的 include 根目录。
isEmpty(LIBDRM_INCLUDE_ROOT): LIBDRM_INCLUDE_ROOT = $$(LIBDRM_INCLUDE_ROOT)
isEmpty(LIBDRM_INCLUDE_ROOT) {
    RK3588_SDK_ROOT = $$clean_path($$PWD/../../rk3588_sdk_ziji)
    LIBDRM_INCLUDE_ROOT = $$RK3588_SDK_ROOT/buildroot/output/rockchip_atk_dlrk3588/host/aarch64-buildroot-linux-gnu/sysroot/usr/include
}
!exists($$LIBDRM_INCLUDE_ROOT/xf86drm.h) {
    error("xf86drm.h not found in target sysroot")
}
!exists($$LIBDRM_INCLUDE_ROOT/libdrm/drm.h) {
    error("drm.h not found in target sysroot")
}
INCLUDEPATH += $$LIBDRM_INCLUDE_ROOT \
               $$LIBDRM_INCLUDE_ROOT/libdrm

INCLUDEPATH += $$PWD/libs/include \
               $$PWD/libs/include/rga

isEmpty(RGA_LIBRARY): RGA_LIBRARY = $$(RGA_LIBRARY)
isEmpty(RGA_LIBRARY): RGA_LIBRARY = $$PWD/libs/librga.so.2.1.0
!exists($$RGA_LIBRARY) {
    error("RGA library not found; set RGA_LIBRARY to the target librga")
}
LIBS += $$quote($$RGA_LIBRARY)

DEFINES += QT_NO_BEARER_MANAGEMENT

SOURCES += \
    perceptworker.cpp

HEADERS += \
    perceptworker.h \
    ../../Tongwandou_RK3588_Terminal_Drivers/percept_drv/percept_uapi.h

QT += charts

SOURCES += \
    systemmonitor.cpp

HEADERS += \
    systemmonitor.h \
    ../../Tongwandou_RK3588_Terminal_Drivers/mem_monitor/mem_monitor_uapi.h

SOURCES += cpuaffinitymanager.cpp
HEADERS += cpuaffinitymanager.h
