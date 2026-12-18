#include "mainwindow.h"
#include "perceptworker.h"
#include "snapshotworker.h"
#include "ui_mainwindow.h"
#include "videodisplaywidget.h"
#include "videoworker.h"

#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFileInfo>
#include <QFrame>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QImage>
#include <QLabel>
#include <QMetaObject>
#include <QPixmap>
#include <QPushButton>
#include <QScrollArea>
#include <QSize>
#include <QSizePolicy>
#include <QStackedWidget>
#include <QThread>
#include <QVBoxLayout>

namespace {

constexpr char kSnapshotDirectory[] = "snapshots";
constexpr char kSnapshotTimeFormat[] = "yyyyMMdd_HHmmss_zzz";

} // namespace

/* 创建主窗口、公共页面框架及视频相关工作线程。 */
MainWindow::MainWindow(QWidget *parent)
    : QMainWindow(parent), ui(new Ui::MainWindow) {
    /* 先创建 Designer 控件，再由页面栈接管主窗口中央区域。 */
    ui->setupUi(this);
    ui->menubar->hide();
    ui->statusbar->hide();

    setContentsMargins(0, 0, 0, 0);
    resize(1080, 1920);

    initPages();

    /* 图片保存线程串行处理 JPEG 编码和文件写入。 */
    snapshotThread = new QThread(this);
    snapshotWorker = new SnapshotWorker();
    snapshotWorker->moveToThread(snapshotThread);

    /* 线程结束时释放 SnapshotWorker，避免从 UI 线程直接删除跨线程对象。 */
    connect(snapshotThread, &QThread::finished,
            snapshotWorker, &QObject::deleteLater);
    /* 只有编码和落盘完成后，UI 才更新最近一次抓拍结果。 */
    connect(snapshotWorker, &SnapshotWorker::snapshotSaved,
            this, &MainWindow::onSnapshotSaved);
    connect(snapshotWorker, &SnapshotWorker::snapshotFailed,
            this, &MainWindow::onSnapshotFailed);

    snapshotThread->start();

    videoThread = new QThread(this);        // 创建一个 Qt 线程对象
    videoWorker = new VideoWorker();        // 创建一个负责视频处理的对象，此时执行构造函数
    videoWorker->moveToThread(videoThread); // 将工作对象移动到视频线程

    /* 生命周期管理。 */
    connect(videoThread, &QThread::started,
            videoWorker, &VideoWorker::startWork); // 当视频线程启动时，执行 VideoWorker 的 startWork() 函数
    connect(videoThread, &QThread::finished,
            videoWorker, &QObject::deleteLater);

    /* UI 接收缓冲区索引，像素仍位于 VideoWorker 管理的 DRM 映射中。 */
    connect(videoWorker, &VideoWorker::frameReady,
            this, &MainWindow::onVideoFrameReady);

    /* 绘制完成是 DRM 缓冲区可以被视频线程重新使用的同步点。 */
    connect(videoDisplayWidget, &VideoDisplayWidget::framePainted,
            this, [this]() {
                if (videoWorker)
                    videoWorker->releaseBackpressure();
            });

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
                if (homeVideoStatusValue)
                    homeVideoStatusValue->setText(QStringLiteral("●  链路异常"));
                qCritical() << "[Video System] Error:" << message;
            });

    videoThread->start();

    /* 感知线程阻塞等待低频 GPIO 事件。 */
    perceptThread = new QThread(this);
    perceptWorker = new PerceptWorker();
    perceptWorker->moveToThread(perceptThread);

    connect(perceptThread, &QThread::started,
            perceptWorker, &PerceptWorker::startWork);
    /* 记录设备启动结果；每个驱动事件只提交一次抓拍请求。 */
    connect(perceptWorker, &PerceptWorker::ready,
            this, &MainWindow::onPerceptReady);
    connect(perceptWorker, &PerceptWorker::perceptTriggered,
            this, &MainWindow::onPerceptTriggered);
    connect(perceptWorker, &PerceptWorker::errorOccurred,
            this, &MainWindow::onPerceptError);
    connect(perceptThread, &QThread::finished,
            perceptWorker, &QObject::deleteLater);

    perceptThread->start();
}

/* 按视频线程、图片保存线程的顺序停止本阶段后台任务。 */
MainWindow::~MainWindow() {
    /* 先停止感知线程，关闭退出期间的抓拍请求入口。 */
    if (perceptThread && perceptThread->isRunning()) {
        /* stopWork() 通过原子标志和 eventfd 跨线程安全唤醒 poll()。 */
        perceptWorker->stopWork();
        perceptThread->quit();
        perceptThread->wait();
    }

    /*
     * 切断显示发布并清除指向 DRM 映射的 QImage，再停止视频。
     * DRM 池保留到 VideoWorker 析构，覆盖 UI 释放外部图像视图的时间窗口。
     */
    if (videoWorker) {
        videoWorker->disableDisplay();
        disconnect(videoWorker, &VideoWorker::frameReady,
                   this, &MainWindow::onVideoFrameReady);
        if (videoDisplayWidget)
            videoDisplayWidget->clearFrame();
        videoWorker->releaseBackpressure();
    }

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
        /* 等待已排队的保存任务完成。 */
        const bool flushed = QMetaObject::invokeMethod(
            snapshotWorker, "flush", Qt::BlockingQueuedConnection);
        if (!flushed)
            qWarning() << "[Snapshot] Failed to flush saver queue during shutdown.";

        snapshotThread->quit();
        snapshotThread->wait();
    }

    delete ui;
}

/* 将 VideoWorker 发布的 DRM 缓冲区交给独立视频控件绘制*/
void MainWindow::onVideoFrameReady(int index) {
    // 根据传递过来的索引，获取对应的缓冲区信息
    const VideoFrame *frame = videoWorker->getVideoFrame(index);

    if (!frame || !frame->mapAddr) {
        videoWorker->releaseBackpressure();
        return;
    }

    if (homeVideoStatusValue)
        homeVideoStatusValue->setText(QStringLiteral("●  链路运行中"));

    /* 视频页隐藏时不保留 DRM 映射引用，立即释放本帧背压。 */
    if (!pageStack || pageStack->currentWidget() != videoPage || !videoDisplayWidget) {
        videoWorker->releaseBackpressure();
        return;
    }

    /*
     * 让 Qt 能够直接读取 DRM 缓冲区中的图像
     */
    const QImage frameView(static_cast<uchar *>(frame->mapAddr), // DRM 缓冲区映射后的虚拟地址
                           frame->width,
                           frame->height,
                           frame->pitch,
                           QImage::Format_RGB32);

    videoDisplayWidget->setFrame(frameView); // 最终将这张图片交给 Qt 显示控件
}

/* 感知触发槽函数：向视频流水线提交一次抓拍请求。 */
void MainWindow::onPerceptTriggered() {
    const QDateTime triggeredAt = QDateTime::currentDateTime();
    if (lastTriggerTimeValue)
        lastTriggerTimeValue->setText(
            triggeredAt.toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")));
    if (perceptStateValue)
        perceptStateValue->setText(QStringLiteral("正在提交抓拍请求"));
    if (homePerceptStatusValue)
        homePerceptStatusValue->setText(QStringLiteral("●  正在抓拍"));

    /* 毫秒级时间戳降低连续触发时文件名冲突的概率。 */
    const QString fileName = QStringLiteral("percept_%1.jpg")
                                 .arg(triggeredAt.toString(
                                     QString::fromLatin1(kSnapshotTimeFormat)));
    const QString outputPath = QDir::current().absoluteFilePath(
        QStringLiteral("%1/%2")
            .arg(QString::fromLatin1(kSnapshotDirectory), fileName));

    /* 请求结果区分已接受、已有任务和视频不可用，界面据此同步状态。 */
    const VideoWorker::SnapshotRequestResult result =
        videoWorker->requestSnapshot(outputPath);

    switch (result) {
    case VideoWorker::SnapshotRequestResult::Accepted:
        if (perceptStateValue)
            perceptStateValue->setText(QStringLiteral("已触发，等待视频帧"));
        qInfo().noquote()
            << QStringLiteral("[Snapshot] REQUEST path=%1").arg(outputPath);
        break;
    case VideoWorker::SnapshotRequestResult::Busy:
        /* 已有请求，本次触发不排队。 */
        if (perceptStateValue)
            perceptStateValue->setText(QStringLiteral("抓拍失败：已有请求正在处理"));
        if (homePerceptStatusValue)
            homePerceptStatusValue->setText(QStringLiteral("●  请求忙"));
        qWarning().noquote()
            << QStringLiteral("[Snapshot] FAILED reason=snapshot_busy path=%1")
                   .arg(outputPath);
        break;
    case VideoWorker::SnapshotRequestResult::VideoUnavailable:
        /* 视频未运行，无法抓拍。 */
        if (perceptStateValue)
            perceptStateValue->setText(QStringLiteral("抓拍失败：视频不可用"));
        if (homePerceptStatusValue)
            homePerceptStatusValue->setText(QStringLiteral("●  视频不可用"));
        qWarning().noquote()
            << QStringLiteral("[Snapshot] FAILED reason=video_unavailable path=%1")
                   .arg(outputPath);
        break;
    }
}

/* 触发设备打开成功后，将感知模块切换为等待事件状态。 */
void MainWindow::onPerceptReady() {
    if (perceptDeviceStatusValue)
        perceptDeviceStatusValue->setText(QStringLiteral("在线"));
    if (perceptStateValue)
        perceptStateValue->setText(QStringLiteral("等待 GPIO 触发"));
    if (homePerceptStatusValue)
        homePerceptStatusValue->setText(QStringLiteral("●  等待触发"));
}

/* 显示触发设备错误。 */
void MainWindow::onPerceptError(const QString errorMessage) {
    if (perceptDeviceStatusValue)
        perceptDeviceStatusValue->setText(QStringLiteral("异常"));
    if (perceptStateValue)
        perceptStateValue->setText(errorMessage);
    if (homePerceptStatusValue)
        homePerceptStatusValue->setText(QStringLiteral("●  设备异常"));

    qCritical().noquote() << "[Percept System] Error:" << errorMessage;
}

/* 更新最近一次抓拍信息，并从已落盘文件生成界面预览。 */
void MainWindow::onSnapshotSaved(QString filePath) {
    const QDateTime savedAt = QDateTime::currentDateTime();
    if (perceptStateValue)
        perceptStateValue->setText(QStringLiteral("抓拍保存成功"));
    if (lastSnapshotTimeValue)
        lastSnapshotTimeValue->setText(
            savedAt.toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")));
    if (lastSnapshotPathValue)
        lastSnapshotPathValue->setText(filePath);
    if (homePerceptStatusValue)
        homePerceptStatusValue->setText(QStringLiteral("●  等待触发"));

    /* 从最终文件重新加载预览，同时验证保存路径可被界面侧正常读取。 */
    if (lastSnapshotPreview) {
        const QPixmap pixmap(filePath);
        if (!pixmap.isNull()) {
            lastSnapshotPreview->setPixmap(
                pixmap.scaled(QSize(540, 960),
                              Qt::KeepAspectRatio,
                              Qt::SmoothTransformation));
        } else {
            lastSnapshotPreview->setText(
                QStringLiteral("图片已保存，但预览加载失败\n%1")
                    .arg(QFileInfo(filePath).fileName()));
        }
    }

    qInfo().noquote()
        << QStringLiteral("[Snapshot] UI saved path=%1").arg(filePath);
}

/* 记录抓拍流水线返回的失败原因和对应目标路径。 */
void MainWindow::onSnapshotFailed(QString reason, QString filePath) {
    if (perceptStateValue)
        perceptStateValue->setText(
            QStringLiteral("抓拍失败：%1").arg(reason));
    if (lastSnapshotTimeValue)
        lastSnapshotTimeValue->setText(
            QDateTime::currentDateTime().toString(
                QStringLiteral("yyyy-MM-dd HH:mm:ss")));
    if (lastSnapshotPathValue)
        lastSnapshotPathValue->setText(filePath);
    if (homePerceptStatusValue)
        homePerceptStatusValue->setText(QStringLiteral("●  抓拍失败"));

    qWarning().noquote()
        << QStringLiteral("[Snapshot] FAILED reason=%1 path=%2")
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

    /* 调用方保存返回按钮，后续用于连接返回首页的导航动作。 */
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
     * 用户点击标题、状态或卡片空白位置都能进入对应业务页面。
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

/* 创建系统首页、视频页面和两者共用的页面栈。 */
void MainWindow::initPages() {
    /* 页面切换只改变当前显示内容，不负责业务线程的启动和停止。 */
    pageStack = new QStackedWidget(this);
    setCentralWidget(pageStack);

    /* 定义系统首页和后续业务页面共用的基础风格。 */
    const QString pageStyle = QStringLiteral(
        "QStackedWidget { background: #fffdfb; }"
        "QWidget#homePage, QWidget#videoPage, QWidget#perceptPage "
        "{ background: #fffdfb; color: #252322; }"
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
        QStringLiteral("铜豌豆  |  RK3588 嵌入式终端"));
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
        "视频、内存、感知与线程调度统一监控，各模块独立进入。"));
    homeSubtitle->setWordWrap(true);
    homeSubtitle->setSizePolicy(QSizePolicy::Ignored,
                                QSizePolicy::Preferred);
    homeSubtitle->setStyleSheet(QStringLiteral(
        "color: #746963; font-size: 25px; font-weight: 400;"));

    homeLayout->addWidget(homeKicker);
    homeLayout->addWidget(homeTitle);
    homeLayout->addWidget(homeSubtitle);

    /* 第一个业务模块接入后，用正式模块卡片替换框架阶段说明。 */
    const ModuleCard videoCard = createModuleCard(
        QStringLiteral("零拷贝视频链路"),
        QStringLiteral("初始化中"));
    homeVideoStatusValue = videoCard.statusLabel;

    const ModuleCard perceptCard = createModuleCard(
        QStringLiteral("感知抓拍"),
        QStringLiteral("初始化中"));
    homePerceptStatusValue = perceptCard.statusLabel;

    QGridLayout *moduleGrid = new QGridLayout();
    moduleGrid->setContentsMargins(0, 0, 0, 0);
    moduleGrid->setHorizontalSpacing(22);
    moduleGrid->setVerticalSpacing(22);
    moduleGrid->addWidget(videoCard.frame, 0, 0);
    moduleGrid->addWidget(perceptCard.frame, 0, 1);
    homeLayout->addLayout(moduleGrid);

    QLabel *homeNote = new QLabel(QStringLiteral(
        "页面切换只改变显示，业务任务由各自的工作线程持续处理。"));
    homeNote->setWordWrap(true);
    homeNote->setStyleSheet(QStringLiteral(
        "color: #6f625b; background: #faf3ef; "
        "border-left: 5px solid #ef5a3c; "
        "font-size: 22px; padding: 16px 20px;"));

    homeLayout->addWidget(homeNote);
    homeLayout->addStretch(1);

    /* 创建独立视频页面，画面不再绘制到整个 MainWindow。 */
    videoPage = new QWidget(pageStack);
    videoPage->setObjectName(QStringLiteral("videoPage"));
    QVBoxLayout *videoLayout = new QVBoxLayout(videoPage);
    videoLayout->setContentsMargins(0, 0, 0, 0);
    videoLayout->setSpacing(0);

    QPushButton *videoBackButton = nullptr;
    videoLayout->addWidget(createAppBar(QStringLiteral("零拷贝视频链路"),
                                        &videoBackButton));

    /* 只有该控件持有当前 DRM 映射视图，避免视频覆盖其他页面。 */
    videoDisplayWidget = new VideoDisplayWidget(videoPage);
    videoDisplayWidget->setMinimumHeight(600);
    videoLayout->addWidget(videoDisplayWidget, 1);

    QLabel *pipelineLabel = new QLabel(QStringLiteral(
        "V4L2 采集  →  DMA-BUF 共享  →  RGA 转换  →  DRM 显示"));
    pipelineLabel->setAlignment(Qt::AlignCenter);
    pipelineLabel->setFixedHeight(112);
    pipelineLabel->setStyleSheet(QStringLiteral(
        "color: #9c422f; background: white; border-top: 1px solid #eaded8; "
        "font-size: 27px; font-weight: 600;"));
    videoLayout->addWidget(pipelineLabel);

    pageStack->addWidget(videoPage);

    connect(videoCard.button, &QPushButton::clicked, this, [this]() {
        pageStack->setCurrentWidget(videoPage);
    });
    connect(videoBackButton, &QPushButton::clicked, this, [this]() {
        pageStack->setCurrentWidget(homePage);
    });

    /*
     * 离开视频页时立即丢弃非拥有型 QImage，并解除可能尚未收到
     * framePainted() 的背压，防止采集线程因页面切换停滞。
     */
    connect(pageStack, &QStackedWidget::currentChanged, this, [this](int) {
        if (pageStack->currentWidget() == videoPage)
            return;

        if (videoDisplayWidget)
            videoDisplayWidget->clearFrame();
        if (videoWorker)
            videoWorker->releaseBackpressure();
    });

    /* 创建感知状态与抓拍结果页面。 */
    perceptPage = new QWidget(pageStack);
    perceptPage->setObjectName(QStringLiteral("perceptPage"));
    QVBoxLayout *perceptPageLayout = new QVBoxLayout(perceptPage);
    perceptPageLayout->setContentsMargins(0, 0, 0, 0);
    perceptPageLayout->setSpacing(0);

    QPushButton *perceptBackButton = nullptr;
    perceptPageLayout->addWidget(
        createAppBar(QStringLiteral("感知抓拍"),
                     &perceptBackButton));

    QScrollArea *perceptScroll = new QScrollArea(perceptPage);
    perceptScroll->setWidgetResizable(true);
    perceptScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);

    QWidget *perceptContent = new QWidget();
    perceptContent->setStyleSheet(QStringLiteral("background: #fbf8f5;"));
    QVBoxLayout *perceptLayout = new QVBoxLayout(perceptContent);
    perceptLayout->setContentsMargins(24, 16, 24, 36);
    perceptLayout->setSpacing(22);

    auto createPerceptValue = []() {
        QLabel *value = new QLabel();
        value->setStyleSheet(QStringLiteral(
            "color: #35302d; background: white; border: 1px solid #e1c9bd; "
            "border-radius: 8px; font-size: 25px; padding: 16px;"));
        return value;
    };

    QGroupBox *perceptStatusGroup =
        new QGroupBox(QStringLiteral("感知状态"));
    QGridLayout *perceptStatusGrid =
        new QGridLayout(perceptStatusGroup);
    perceptStatusGrid->setContentsMargins(24, 34, 24, 24);
    perceptStatusGrid->setHorizontalSpacing(18);
    perceptStatusGrid->setVerticalSpacing(18);

    QLabel *deviceLabel = new QLabel(
        QStringLiteral("/dev/percept_ctrl"));
    QLabel *stateLabel = new QLabel(QStringLiteral("当前状态"));
    QLabel *gpioLabel = new QLabel(QStringLiteral("GPIO 输入"));
    QLabel *triggerTimeLabel = new QLabel(
        QStringLiteral("最近触发"));

    perceptDeviceStatusValue = createPerceptValue();
    perceptDeviceStatusValue->setText(QStringLiteral("初始化中"));
    perceptStateValue = createPerceptValue();
    perceptStateValue->setText(QStringLiteral("等待设备启动"));
    perceptStateValue->setWordWrap(true);
    QLabel *gpioValue = createPerceptValue();
    gpioValue->setText(QStringLiteral("GPIO1_B0"));
    lastTriggerTimeValue = createPerceptValue();
    lastTriggerTimeValue->setText(QStringLiteral("尚未触发"));

    perceptStatusGrid->addWidget(deviceLabel, 0, 0);
    perceptStatusGrid->addWidget(stateLabel, 0, 1);
    perceptStatusGrid->addWidget(perceptDeviceStatusValue, 1, 0);
    perceptStatusGrid->addWidget(perceptStateValue, 1, 1);
    perceptStatusGrid->addWidget(gpioLabel, 2, 0);
    perceptStatusGrid->addWidget(triggerTimeLabel, 2, 1);
    perceptStatusGrid->addWidget(gpioValue, 3, 0);
    perceptStatusGrid->addWidget(lastTriggerTimeValue, 3, 1);
    perceptLayout->addWidget(perceptStatusGroup);

    QGroupBox *triggerFlowGroup =
        new QGroupBox(QStringLiteral("触发链路"));
    QVBoxLayout *triggerFlowLayout =
        new QVBoxLayout(triggerFlowGroup);
    QLabel *triggerFlowLabel = new QLabel(QStringLiteral(
        "GPIO 下降沿  →  中断处理  →  等待队列唤醒  →  "
        "视频帧抓拍  →  JPEG 保存"));
    triggerFlowLabel->setWordWrap(true);
    triggerFlowLabel->setAlignment(Qt::AlignCenter);
    triggerFlowLabel->setStyleSheet(QStringLiteral(
        "color: #9c422f; background: #fff3ed; border-radius: 10px; "
        "font-size: 27px; font-weight: 600; padding: 24px;"));
    triggerFlowLayout->addWidget(triggerFlowLabel);
    perceptLayout->addWidget(triggerFlowGroup);

    QGroupBox *snapshotResultGroup =
        new QGroupBox(QStringLiteral("最近一次抓拍"));
    QVBoxLayout *snapshotResultLayout =
        new QVBoxLayout(snapshotResultGroup);
    snapshotResultLayout->setContentsMargins(24, 34, 24, 24);
    snapshotResultLayout->setSpacing(16);

    lastSnapshotPreview = new QLabel(
        QStringLiteral("尚无抓拍图片"));
    lastSnapshotPreview->setAlignment(Qt::AlignCenter);
    lastSnapshotPreview->setMinimumHeight(420);
    lastSnapshotPreview->setStyleSheet(QStringLiteral(
        "color: #8b7e77; background: #eee7e2; border-radius: 10px; "
        "font-size: 28px;"));

    lastSnapshotTimeValue = createPerceptValue();
    lastSnapshotTimeValue->setText(QStringLiteral("尚未保存"));
    lastSnapshotPathValue = createPerceptValue();
    lastSnapshotPathValue->setText(QStringLiteral("—"));
    lastSnapshotPathValue->setWordWrap(true);

    snapshotResultLayout->addWidget(lastSnapshotPreview);
    snapshotResultLayout->addWidget(
        new QLabel(QStringLiteral("保存时间")));
    snapshotResultLayout->addWidget(lastSnapshotTimeValue);
    snapshotResultLayout->addWidget(
        new QLabel(QStringLiteral("文件路径")));
    snapshotResultLayout->addWidget(lastSnapshotPathValue);
    perceptLayout->addWidget(snapshotResultGroup);
    perceptLayout->addStretch(1);

    perceptScroll->setWidget(perceptContent);
    perceptPageLayout->addWidget(perceptScroll, 1);
    pageStack->addWidget(perceptPage);

    connect(perceptCard.button, &QPushButton::clicked,
            this, [this]() {
                pageStack->setCurrentWidget(perceptPage);
            });
    connect(perceptBackButton, &QPushButton::clicked,
            this, [this]() {
                pageStack->setCurrentWidget(homePage);
            });

    homeScroll->setWidget(homeContent);
    homePageLayout->addWidget(homeScroll, 1);

    /* 首页和视频页共用同一页面栈，启动后默认显示首页。 */
    pageStack->addWidget(homePage);
    pageStack->setCurrentWidget(homePage);
}
