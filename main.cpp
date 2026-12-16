#include "mainwindow.h"
#include <QApplication>
#include <QDebug>
#include <QScreen>

int main(int argc, char *argv[]) {
    // 1. 禁用Qt的高DPI自动缩放（Qt5）
    // 尽量让界面坐标与物理像素保持一致
    // 必须在创建QApplication之前设置
    QApplication::setAttribute(Qt::AA_DisableHighDpiScaling);

    // 2. 创建Qt应用程序对象
    // 初始化图形环境和应用程序相关资源
    QApplication application(argc, argv);

    // 3. 获取当前系统主屏幕的对象指针
    QScreen *screen = QGuiApplication::primaryScreen();

    // 4. 判断是否成功获取屏幕信息
    if (screen) {
        // 获取屏幕矩形区域
        // 包括位置、宽度、高度
        const QRect geometry = screen->geometry();

        // 输出屏幕宽度、高度和设备像素比例
        qInfo() << "[Screen] Detected resolution:"
                << geometry.width()
                << "x"
                << geometry.height()
                << "devicePixelRatio:"
                << screen->devicePixelRatio();
    } else {
        // 获取主屏幕失败，输出警告信息
        qWarning() << "[Screen] No primary screen was reported by Qt.";
    }

    // 5. 创建主窗口对象
    // 自动调用MainWindow的构造函数
    MainWindow window;

    // 6. 请求全屏显示主窗口
    window.showFullScreen();

    // 7. 进入Qt主事件循环
    // 等待并处理用户操作、窗口重绘等事件
    // 事件循环退出后，将退出码返回给操作系统
    return application.exec();
}