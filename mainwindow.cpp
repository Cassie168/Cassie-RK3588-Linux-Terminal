#include "mainwindow.h"
#include "ui_mainwindow.h"

#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QScrollArea>
#include <QSizePolicy>
#include <QStackedWidget>
#include <QVBoxLayout>

#include "snapshotworker.h"
#include "videoworker.h"

#include <QDebug>
#include <QMetaObject>
#include <QThread>

/* 创建主窗口并初始化公共页面框架 */
MainWindow::MainWindow(QWidget *parent)
    : QMainWindow(parent), ui(new Ui::MainWindow) {
    /* 先创建 Designer 控件，再用页面栈接管中央区域。 */
    ui->setupUi(this);

    // 隐藏菜单栏和状态栏
    ui->menubar->hide();
    ui->statusbar->hide();

    // 让页面栈接管主窗口中央区域
    setContentsMargins(0, 0, 0, 0);
    resize(1080, 1920);

    initPages();

    /* 图片保存线程串行处理 JPEG 编码和文件写入。 */
    snapshotThread = new QThread(this);
    snapshotWorker = new SnapshotWorker();
    snapshotWorker->moveToThread(snapshotThread); // 将图片保存对象移到保存线程

    /* 线程结束时释放 SnapshotWorker，避免从 UI 线程直接删除跨线程对象。 */
    connect(snapshotThread, &QThread::finished,
            snapshotWorker, &QObject::deleteLater);
    /* 只有编码和落盘完成后，UI 才更新最近一次抓拍结果。 */
    connect(snapshotWorker, &SnapshotWorker::snapshotSaved,
            this, &MainWindow::onSnapshotSaved);
    connect(snapshotWorker, &SnapshotWorker::snapshotFailed,
            this, &MainWindow::onSnapshotFailed);

    snapshotThread->start();

    videoThread = new QThread(this);
    videoWorker = new VideoWorker();
    videoWorker->moveToThread(videoThread);

    /* 生命周期管理。 */
    connect(videoThread, &QThread::started,
            videoWorker, &VideoWorker::startWork);
    connect(videoThread, &QThread::finished,
            videoWorker, &QObject::deleteLater);

    /* 抓拍参数按值进入保存线程，其中 QImage 已拥有独立像素内存。 */
    connect(videoWorker, &VideoWorker::snapshotFrameReady,
            snapshotWorker, &SnapshotWorker::saveSnapshot,
            Qt::QueuedConnection);

    /* 帧转换阶段失败时不会进入保存线程，直接复用统一的失败展示入口。 */
    connect(videoWorker, &VideoWorker::snapshotFailed,
            this, &MainWindow::onSnapshotFailed);

    /* 视频初始化或采集错误回到 UI 线程记录。 */
    connect(videoWorker, &VideoWorker::errorOccurred,
            this, [this](const QString &message) {
                qCritical() << "[Video System] Error:" << message;
            });

    videoThread->start();
}

MainWindow::~MainWindow() {
    /* 停止采集时，VideoWorker 会结束尚未完成的抓拍请求。 */
    if (videoThread && videoThread->isRunning()) {
        /* stopWork() 通过原子状态通知视频线程，可从 UI 线程调用。 */
        videoWorker->stopWork();
        videoThread->quit();
        videoThread->wait();
    }

    /*
     * 视频停止后不会再产生新的保存任务。
     * BlockingQueuedConnection 使 flush() 成为保存队列同步点。
     */
    if (snapshotThread && snapshotThread->isRunning()) {
        QMetaObject::invokeMethod(snapshotWorker,
                                  "flush",
                                  Qt::BlockingQueuedConnection);
        snapshotThread->quit();
        snapshotThread->wait();
    }

    delete ui;
}

/* 图片编码和落盘已经完成。 */
void MainWindow::onSnapshotSaved(QString filePath) {
    qInfo().noquote()
        << QStringLiteral("[Snapshot] UI saved path=%1").arg(filePath);
}

/* 显示视频转换或图片保存阶段返回的失败结果。 */
void MainWindow::onSnapshotFailed(QString reason, QString filePath) {
    qWarning().noquote()
        << QStringLiteral("[Snapshot] UI failed reason=%1 path=%2")
               .arg(reason, filePath);
}

/* 创建业务页面共用的顶部标题栏。 */
QFrame *MainWindow::createAppBar(const QString &title,
                                 QPushButton **backButton) {
    QFrame *bar = new QFrame();
    bar->setFixedHeight(132);
    bar->setStyleSheet(QStringLiteral(
        "QFrame { background: white; border-bottom: 1px solid #eaded8; }"));

    QHBoxLayout *layout = new QHBoxLayout(bar);
    layout->setContentsMargins(24, 14, 30, 14);

    QPushButton *back = new QPushButton(QStringLiteral("‹"));
    back->setFixedSize(92, 92);
    back->setStyleSheet(QStringLiteral(
        "QPushButton { color: #35302d; background: #fff3ed; border: none; "
        "border-radius: 10px; font-size: 58px; font-weight: 400; padding: 0; }"
        "QPushButton:pressed { color: #ef5a3c; background: #ffe7dc; }"));

    QLabel *titleLabel = new QLabel(title);
    titleLabel->setStyleSheet(QStringLiteral(
        "color: #252322; font-size: 44px; font-weight: 600;"));

    layout->addWidget(back);
    layout->addWidget(titleLabel);
    layout->addStretch(1);

    *backButton = back;
    return bar;
}

/* 创建首页使用的模块入口卡片。 */
MainWindow::ModuleCard MainWindow::createModuleCard(
    const QString &title,
    const QString &initialStatus) {
    QFrame *frame = new QFrame();
    frame->setMinimumHeight(270);
    frame->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    frame->setStyleSheet(QStringLiteral(
        "QFrame { background: white; border: 2px solid #e1c9bd; "
        "border-radius: 14px; }"));

    /*
     * 内容层负责显示标题和状态，透明按钮覆盖整张卡片。
     * 用户点击标题、状态或卡片空白位置都能进入对应页面。
     */
    QGridLayout *stackLayout = new QGridLayout(frame);
    stackLayout->setContentsMargins(0, 0, 0, 0);
    stackLayout->setSpacing(0);

    QWidget *content = new QWidget(frame);
    content->setStyleSheet(QStringLiteral("background: transparent;"));
    QVBoxLayout *cardLayout = new QVBoxLayout(content);
    cardLayout->setContentsMargins(26, 24, 26, 24);
    cardLayout->setSpacing(12);

    QHBoxLayout *cardHeader = new QHBoxLayout();
    QLabel *titleLabel = new QLabel(title);
    titleLabel->setMinimumHeight(52);
    titleLabel->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    titleLabel->setStyleSheet(QStringLiteral(
        "color: #282523; font-size: 31px; font-weight: 600; border: none;"));

    QLabel *arrowLabel = new QLabel(QStringLiteral("↗"));
    arrowLabel->setMinimumHeight(52);
    arrowLabel->setAlignment(Qt::AlignRight | Qt::AlignTop);
    arrowLabel->setStyleSheet(QStringLiteral(
        "color: #c8b8b0; font-size: 31px; font-weight: 400; border: none;"));

    cardHeader->addWidget(titleLabel, 1);
    cardHeader->addWidget(arrowLabel);

    QLabel *statusLabel = new QLabel(
        QStringLiteral("●  %1").arg(initialStatus));
    statusLabel->setMinimumHeight(40);
    statusLabel->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    statusLabel->setStyleSheet(QStringLiteral(
        "color: #2f8a62; font-size: 23px; font-weight: 500; border: none;"));

    cardLayout->addLayout(cardHeader);
    cardLayout->addStretch(1);
    cardLayout->addWidget(statusLabel);

    QPushButton *button = new QPushButton(frame);
    button->setCursor(Qt::PointingHandCursor);
    button->setStyleSheet(QStringLiteral(
        "QPushButton { background: transparent; border: none; padding: 0; }"
        "QPushButton:pressed { background: rgba(239, 90, 60, 24); }"));

    stackLayout->addWidget(content, 0, 0);
    stackLayout->addWidget(button, 0, 0);

    return ModuleCard{ frame, button, statusLabel };
}

/* 创建页面栈和系统首页。 */
void MainWindow::initPages() {
    /* 页面切换只改变当前显示内容，不负责业务线程的启动和停止。 */
    pageStack = new QStackedWidget(this); // 能够管理多个页面的容器，同一时间只显示其中一个页面
    setCentralWidget(pageStack);

    /* 定义系统首页和后续业务页面共用的基础风格。 */
    const QString pageStyle = QStringLiteral(
        "QStackedWidget { background: #fffdfb; }"
        "QWidget#homePage { background: #fffdfb; color: #252322; }"
        "QScrollArea { background: transparent; border: none; }"
        "QScrollBar:vertical { background: #f4ece7; width: 16px; margin: 0; }"
        "QScrollBar::handle:vertical { background: #d7b7a8; "
        "border-radius: 8px; min-height: 100px; }"
        "QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical "
        "{ height: 0; }"
        "QLabel { color: #35302d; font-size: 26px; }"
        "QPushButton { min-height: 88px; color: #342f2c; background: white; "
        "border: 1px solid #ddc9bf; border-radius: 10px; "
        "font-size: 28px; font-weight: 600; padding: 8px 24px; }"
        "QPushButton:pressed { background: #fff0e9; "
        "border-color: #ef5a3c; }");
    pageStack->setStyleSheet(pageStyle);

    /* 创建系统首页。 */
    homePage = new QWidget(pageStack);
    homePage->setObjectName(QStringLiteral("homePage"));

    QVBoxLayout *homePageLayout = new QVBoxLayout(homePage);
    homePageLayout->setContentsMargins(0, 0, 0, 0);
    homePageLayout->setSpacing(0);

    /* 首页标题栏。 */
    QFrame *homeHeader = new QFrame(homePage);
    homeHeader->setFixedHeight(154);
    homeHeader->setStyleSheet(QStringLiteral(
        "QFrame { background: white; border-bottom: 1px solid #eaded8; }"));

    QHBoxLayout *homeHeaderLayout = new QHBoxLayout(homeHeader);
    homeHeaderLayout->setContentsMargins(34, 18, 34, 18);

    QLabel *brandMark = new QLabel(QStringLiteral("RK"));
    brandMark->setAlignment(Qt::AlignCenter);
    brandMark->setFixedSize(88, 88);
    brandMark->setStyleSheet(QStringLiteral(
        "color: white; background: #ef5a3c; border-radius: 12px; "
        "font-size: 31px; font-weight: 700;"));

    QLabel *brandTitle = new QLabel(
        QStringLiteral("wmk  |  RK3588 嵌入式终端"));
    brandTitle->setStyleSheet(QStringLiteral(
        "color: #252322; font-size: 38px; font-weight: 600;"));

    QLabel *frameworkStatus = new QLabel(QStringLiteral("●  框架就绪"));
    frameworkStatus->setStyleSheet(QStringLiteral(
        "color: #33765a; font-size: 24px; font-weight: 600;"));

    homeHeaderLayout->addWidget(brandMark);
    homeHeaderLayout->addSpacing(18);
    homeHeaderLayout->addWidget(brandTitle);
    homeHeaderLayout->addStretch(1);
    homeHeaderLayout->addWidget(frameworkStatus);
    homePageLayout->addWidget(homeHeader);

    /* 首页内容使用滚动区域，后续增加模块卡片后仍能适配竖屏。 */
    QScrollArea *homeScroll = new QScrollArea(homePage);
    homeScroll->setWidgetResizable(true);
    homeScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);

    QWidget *homeContent = new QWidget();
    homeContent->setStyleSheet(QStringLiteral("background: #fffdfb;"));
    homeContent->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);

    QVBoxLayout *homeLayout = new QVBoxLayout(homeContent);
    homeLayout->setContentsMargins(42, 34, 42, 44);
    homeLayout->setSpacing(24);

    QLabel *homeKicker = new QLabel(
        QStringLiteral("RK3588 HIGH-PERFORMANCE TERMINAL"));
    homeKicker->setStyleSheet(QStringLiteral(
        "color: #ef5a3c; font-size: 22px; font-weight: 600;"));

    QLabel *homeTitle = new QLabel(
        QStringLiteral("异构多核高性能嵌入式终端系统"));
    homeTitle->setWordWrap(true);
    homeTitle->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    homeTitle->setStyleSheet(QStringLiteral(
        "color: #202124; font-size: 48px; font-weight: 600;"));

    QLabel *homeSubtitle = new QLabel(QStringLiteral(
        "主界面和页面栈已经建立，后续将依次接入视频、感知、"
        "内存监控和线程调度模块。"));
    homeSubtitle->setWordWrap(true);
    homeSubtitle->setSizePolicy(QSizePolicy::Ignored,
                                QSizePolicy::Preferred);
    homeSubtitle->setStyleSheet(QStringLiteral(
        "color: #746963; font-size: 25px; font-weight: 400;"));

    homeLayout->addWidget(homeKicker);
    homeLayout->addWidget(homeTitle);
    homeLayout->addWidget(homeSubtitle);

    QFrame *frameworkPanel = new QFrame();
    frameworkPanel->setStyleSheet(QStringLiteral(
        "QFrame { background: #fff3ed; border: 1px solid #f0d4c7; "
        "border-radius: 12px; }"));

    QVBoxLayout *frameworkLayout = new QVBoxLayout(frameworkPanel);
    frameworkLayout->setContentsMargins(28, 24, 28, 24);
    frameworkLayout->setSpacing(12);

    QLabel *frameworkTitle = new QLabel(QStringLiteral("当前阶段"));
    frameworkTitle->setStyleSheet(QStringLiteral(
        "color: #302d2b; font-size: 30px; font-weight: 600; "
        "background: transparent;"));

    QLabel *frameworkText = new QLabel(QStringLiteral(
        "系统首页、页面栈和通用页面组件已经完成。"
        "业务页面和工作线程将在对应模块中加入。"));
    frameworkText->setWordWrap(true);
    frameworkText->setStyleSheet(QStringLiteral(
        "color: #4c403a; font-size: 24px; background: transparent;"));

    frameworkLayout->addWidget(frameworkTitle);
    frameworkLayout->addWidget(frameworkText);
    homeLayout->addWidget(frameworkPanel);

    QLabel *homeNote = new QLabel(QStringLiteral(
        "页面切换只改变显示，业务任务由各自的工作线程持续处理。"));
    homeNote->setWordWrap(true);
    homeNote->setStyleSheet(QStringLiteral(
        "color: #6f625b; background: #faf3ef; "
        "border-left: 5px solid #dd3817; "
        "font-size: 22px; padding: 16px 20px;"));

    homeLayout->addWidget(homeNote);
    homeLayout->addStretch(1);

    homeScroll->setWidget(homeContent);
    homePageLayout->addWidget(homeScroll, 1);

    pageStack->addWidget(homePage);        // 将 homePage 这个首页对象添加到 pageStack 中
    pageStack->setCurrentWidget(homePage); // 表示当前显示首页
}