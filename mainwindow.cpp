#include "mainwindow.h"
#include "cpuaffinitymanager.h"
#include "perceptworker.h"
#include "snapshotworker.h"
#include "systemmonitor.h"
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
#include <QLabel>
#include <QMetaObject>
#include <QPainter>
#include <QPixmap>
#include <QProgressBar>
#include <QPushButton>
#include <QScrollArea>
#include <QSizePolicy>
#include <QStackedWidget>
#include <QStringList>
#include <QThread>
#include <QVBoxLayout>

using namespace QtCharts;

namespace {

constexpr int kMonitorIntervalMs = 1000;
constexpr quint64 kPageSizeBytes = 4096;
constexpr char kSnapshotDirectory[] = "snapshots";
constexpr char kSnapshotTimeFormat[] = "yyyyMMdd_HHmmss_zzz";

/* 按数量级将字节数格式化为界面使用的二进制容量文本。 */
QString formatBytes(quint64 bytes) {
    constexpr double kKiB = 1024.0;
    constexpr double kMiB = kKiB * 1024.0;
    constexpr double kGiB = kMiB * 1024.0;

    if (bytes >= static_cast<quint64>(kGiB))
        return QStringLiteral("%1 GiB").arg(bytes / kGiB, 0, 'f', 2);
    if (bytes >= static_cast<quint64>(kMiB))
        return QStringLiteral("%1 MiB").arg(bytes / kMiB, 0, 'f', 2);
    return QStringLiteral("%1 KiB").arg(bytes / kKiB, 0, 'f', 2);
}

/* 将无有效空闲块时使用的负 order 转换为可读文本。 */
QString formatOrder(qint32 order) {
    return order >= 0 ? QString::number(order) : QStringLiteral("无");
}

/* 根据 Buddy order 计算对应连续块的字节数。 */
quint64 buddyBlockBytes(qint32 order) {
    return order >= 0 ? kPageSizeBytes << order : 0;
}

/* 从 UAPI 定长字符数组中提取 zone 名称。 */
QString zoneName(const atk_mem_zone_snapshot &zone) {
    const QByteArray name(zone.zone_name, ATK_MEM_ZONE_NAME_LEN);
    return QString::fromLatin1(name.constData());
}

/* 汇总全部已采集 zone 在指定 order 上的空闲块数量。 */
quint64 countBlocksAtOrder(const atk_mem_snapshot &memory, qint32 order) {
    if (order < 0 || order >= static_cast<qint32>(ATK_MEM_ORDER_COUNT))
        return 0;

    quint64 count = 0;
    for (quint32 zoneIndex = 0; zoneIndex < memory.zone_count; ++zoneIndex)
        count += memory.zones[zoneIndex].nr_free[order];
    return count;
}

/* 按 zone 和 order 生成整理前后的 Buddy 空闲块对比文本。 */
QString zoneOrderDelta(const atk_mem_snapshot &before,
                       const atk_mem_snapshot &after) {
    QStringList zoneLines;
    /* 两份快照来自同一 UAPI，zone 数组按驱动固定顺序一一对应。 */
    for (quint32 zoneIndex = 0; zoneIndex < before.zone_count; ++zoneIndex) {
        const atk_mem_zone_snapshot &beforeZone = before.zones[zoneIndex];
        const atk_mem_zone_snapshot &afterZone = after.zones[zoneIndex];
        QStringList orderChanges;
        for (qint32 order = static_cast<qint32>(ATK_MEM_ORDER_COUNT) - 1;
             order >= 0; --order) {
            orderChanges.append(QStringLiteral("order %1：%2 → %3")
                                    .arg(order)
                                    .arg(beforeZone.nr_free[order])
                                    .arg(afterZone.nr_free[order]));
        }

        zoneLines.append(QStringLiteral("%1 zone：max order %2（%3） → %4（%5）\n%6")
                             .arg(zoneName(beforeZone),
                                  formatOrder(beforeZone.max_order),
                                  formatBytes(buddyBlockBytes(beforeZone.max_order)),
                                  formatOrder(afterZone.max_order),
                                  formatBytes(buddyBlockBytes(afterZone.max_order)),
                                  orderChanges.join(QLatin1Char('\n'))));
    }
    return zoneLines.join(QLatin1Char('\n'));
}

} // namespace

/* 创建主窗口、公共页面框架以及视频、感知和系统监控工作线程。 */
MainWindow::MainWindow(QWidget *parent)
    : QMainWindow(parent), ui(new Ui::MainWindow) {
    /* 先创建 Designer 控件，再由页面栈接管主窗口中央区域。 */
    ui->setupUi(this);
    ui->menubar->hide();
    ui->statusbar->hide();

    setContentsMargins(0, 0, 0, 0);
    resize(1080, 1920);

    // 初始化页面
    initPages();

    /*########## 内存监控 ##########*/
    systemMonitorThread = new QThread(this);
    /* Worker 不设置父对象，才能移动到专用线程并由 finished 信号销毁。 */
    sysMonitor = new SystemMonitor();
    sysMonitor->moveToThread(systemMonitorThread);

    /* 线程启动后再创建定时器和打开驱动，保证资源归属正确的线程。 */
    connect(systemMonitorThread, &QThread::started,
            sysMonitor, [this]() {
                sysMonitor->startMonitoring(kMonitorIntervalMs);
            });
    connect(systemMonitorThread, &QThread::finished,
            sysMonitor, &QObject::deleteLater);

    /* 跨线程信号由 Qt 排队，图表和控件在 UI 线程更新。 */
    connect(sysMonitor, &SystemMonitor::cpuRateUpdated,
            this, &MainWindow::updateCpuChart);
    connect(sysMonitor, &SystemMonitor::memRateUpdated,
            this, &MainWindow::updateMemChart);
    connect(sysMonitor, &SystemMonitor::cmaRateUpdated,
            this, &MainWindow::updateCmaChart);
    connect(sysMonitor, &SystemMonitor::memorySnapshotUpdated,
            this, &MainWindow::updateMemoryPage);

    /* 采样失败时保留上一份界面数据，并更新首页内存模块状态。 */
    connect(sysMonitor, &SystemMonitor::errorOccurred,
            this, [this](const QString &errorMessage) {
                m_memoryState = ModuleState::Error;
                setHomeModuleStatus(homeMemoryStatusValue,
                                    homeMemorySummaryStatusValue,
                                    QStringLiteral("采样异常"));
                updateSystemStatus();
                qCritical().noquote() << "[SystemMonitor]" << errorMessage;
            });

    connect(this, &MainWindow::globalCompactionRequested,
            sysMonitor, &SystemMonitor::requestGlobalCompaction,
            Qt::QueuedConnection);
    connect(sysMonitor, &SystemMonitor::compactionSubmitted,
            this, &MainWindow::onCompactionSubmitted);
    connect(sysMonitor, &SystemMonitor::compactionFinished,
            this, &MainWindow::onCompactionFinished);
    connect(sysMonitor, &SystemMonitor::compactionFailed,
            this, &MainWindow::onCompactionFailed);

    systemMonitorThread->start();

    /*########## 抓拍保存 ##########*/
    snapshotThread = new QThread(this);
    snapshotWorker = new SnapshotWorker();
    snapshotWorker->moveToThread(snapshotThread);

    connect(snapshotThread, &QThread::started,
            snapshotWorker, &SnapshotWorker::initializeThread);
    /* 线程结束时释放 SnapshotWorker，避免从 UI 线程直接删除跨线程对象。 */
    connect(snapshotThread, &QThread::finished,
            snapshotWorker, &QObject::deleteLater);
    /* 只有编码和落盘完成后，UI 才更新最近一次抓拍结果。 */
    connect(snapshotWorker, &SnapshotWorker::snapshotSaved,
            this, &MainWindow::onSnapshotSaved);
    connect(snapshotWorker, &SnapshotWorker::snapshotFailed,
            this, &MainWindow::onSnapshotFailed);

    snapshotThread->start();

    /*########## 视频显示 ##########*/
    videoThread = new QThread(this);
    videoWorker = new VideoWorker();
    videoWorker->moveToThread(videoThread);

    /* 生命周期管理。 */
    connect(videoThread, &QThread::started,
            videoWorker, &VideoWorker::startWork);
    connect(videoThread, &QThread::finished,
            videoWorker, &QObject::deleteLater);

    /* UI 接收缓冲区索引，像素仍位于 VideoWorker 管理的 DRM 映射中 */
    connect(videoWorker, &VideoWorker::frameReady,
            this, &MainWindow::onVideoFrameReady);
    
    /* 绘制完成是 DRM 缓冲区可以被视频线程重新使用的同步点 */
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
                m_videoState = ModuleState::Error;
                setHomeModuleStatus(homeVideoStatusValue,
                                    homeVideoSummaryStatusValue,
                                    QStringLiteral("链路异常"));
                updateSystemStatus();
                qCritical() << "[Video System] Error:" << message;
            });

    videoThread->start();

    /*########## 感知线程 ##########*/
    perceptThread = new QThread(this);
    perceptWorker = new PerceptWorker();
    perceptWorker->moveToThread(perceptThread);

    connect(perceptThread, &QThread::started,
            perceptWorker, &PerceptWorker::startWork);
    /* 设备成功打开后标记在线；每个驱动事件只提交一次抓拍请求。 */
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

/* 按监控、感知、视频和图片保存线程的顺序停止后台任务。 */
MainWindow::~MainWindow() {
    /* 先停止系统监控，关闭退出期间的采样更新来源。 */
    if (systemMonitorThread && systemMonitorThread->isRunning()) {
        /* 阻塞等待 stopMonitoring() 完成，之后才退出其事件循环。 */
        QMetaObject::invokeMethod(sysMonitor,
                                  "stopMonitoring",
                                  Qt::BlockingQueuedConnection);
        systemMonitorThread->quit();
        systemMonitorThread->wait();
        sysMonitor = nullptr;
    }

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

/* 同步更新首页摘要和对应模块卡片，避免重复设置相同文本。 */
void MainWindow::setHomeModuleStatus(QLabel *cardValue,
                                     QLabel *summaryValue,
                                     const QString &status) {
    const QString cardText = QStringLiteral("●  %1").arg(status);
    if (cardValue && cardValue->text() != cardText)
        cardValue->setText(cardText);
    if (summaryValue && summaryValue->text() != status)
        summaryValue->setText(status);
}

/* 根据视频、内存和感知模块状态更新系统总状态。 */
void MainWindow::updateSystemStatus() {
    if (!homeSystemStatusValue)
        return;

    QString statusText;
    QString statusColor;

    if (m_videoState == ModuleState::Error || m_memoryState == ModuleState::Error || m_perceptState == ModuleState::Error) {
        statusText = QStringLiteral("●  系统异常");
        statusColor = QStringLiteral("#c44732");
    } else if (m_videoState == ModuleState::Healthy && m_memoryState == ModuleState::Healthy && m_perceptState == ModuleState::Healthy) {
        statusText = QStringLiteral("●  系统正常");
        statusColor = QStringLiteral("#33765a");
    } else {
        statusText = QStringLiteral("●  系统初始化中");
        statusColor = QStringLiteral("#b26b2f");
    }

    if (homeSystemStatusValue->text() == statusText)
        return;

    homeSystemStatusValue->setText(statusText);
    homeSystemStatusValue->setStyleSheet(
        QStringLiteral("color: %1; font-size: 24px; font-weight: 600;")
            .arg(statusColor));
}

/* 将 VideoWorker 发布的 DRM 缓冲区交给独立视频控件绘制。 */
void MainWindow::onVideoFrameReady(int index) {
    const VideoFrame *frame = videoWorker->getVideoFrame(index);

    if (!frame || !frame->mapAddr) {
        videoWorker->releaseBackpressure();
        return;
    }

    m_videoState = ModuleState::Healthy;
    setHomeModuleStatus(homeVideoStatusValue,
                        homeVideoSummaryStatusValue,
                        QStringLiteral("链路运行中"));
    updateSystemStatus();

    /* 视频页隐藏时不保留 DRM 映射引用，立即释放本帧背压。 */
    if (!pageStack || pageStack->currentWidget() != videoPage || !videoDisplayWidget) {
        videoWorker->releaseBackpressure();
        return;
    }

    /*
     * 构造外部内存视图；QImage 不复制像素，直到 paintEvent() 完成前
     * VideoWorker 都会通过背压保持该 DRM 缓冲区不被复用。
     */
    const QImage frameView(static_cast<uchar *>(frame->mapAddr),
                           frame->width,
                           frame->height,
                           frame->pitch,
                           QImage::Format_RGB32);
    videoDisplayWidget->setFrame(frameView);
}

/* 首次绘制完成后设置 UI 线程名称和 CPU 亲和性。 */
void MainWindow::paintEvent(QPaintEvent *event) {
    QMainWindow::paintEvent(event);

    if (!m_uiAffinityApplied) {
        /* 延迟到首次绘制后绑定，避免影响 Qt 启动阶段的界面初始化。 */
        CpuAffinityManager::setThreadName("Main_UI");
        CpuAffinityManager::bindToCore(7);
        m_uiAffinityApplied = true;
    }
}

/* 感知触发槽函数：向视频流水线提交一次抓拍请求。 */
void MainWindow::onPerceptTriggered() {
    const QDateTime triggeredAt = QDateTime::currentDateTime();
    if (lastTriggerTimeValue)
        lastTriggerTimeValue->setText(
            triggeredAt.toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")));
    if (perceptStateValue)
        perceptStateValue->setText(QStringLiteral("正在提交抓拍请求"));
    setHomeModuleStatus(homePerceptStatusValue,
                        homePerceptSummaryStatusValue,
                        QStringLiteral("正在抓拍"));

    /* 毫秒级时间戳降低连续触发时文件名冲突的概率。 */
    const QString fileName = QStringLiteral("percept_%1.jpg")
                                 .arg(triggeredAt.toString(
                                     QString::fromLatin1(kSnapshotTimeFormat)));
    const QString outputPath = QDir::current().absoluteFilePath(
        QStringLiteral("%1/%2")
            .arg(QString::fromLatin1(kSnapshotDirectory), fileName));

    /* 发送抓拍请求 */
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
        setHomeModuleStatus(homePerceptStatusValue,
                            homePerceptSummaryStatusValue,
                            QStringLiteral("请求忙"));
        qWarning().noquote()
            << QStringLiteral("[Snapshot] FAILED reason=snapshot_busy path=%1")
                   .arg(outputPath);
        break;
    case VideoWorker::SnapshotRequestResult::VideoUnavailable:
        /* 视频未运行，无法抓拍。 */
        if (perceptStateValue)
            perceptStateValue->setText(QStringLiteral("抓拍失败：视频不可用"));
        setHomeModuleStatus(homePerceptStatusValue,
                            homePerceptSummaryStatusValue,
                            QStringLiteral("视频不可用"));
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
    m_perceptState = ModuleState::Healthy;
    setHomeModuleStatus(homePerceptStatusValue,
                        homePerceptSummaryStatusValue,
                        QStringLiteral("等待触发"));
    updateSystemStatus();
}

/* 显示触发设备错误，并将感知模块计入系统异常状态。 */
void MainWindow::onPerceptError(const QString &errorMessage) {
    if (perceptDeviceStatusValue)
        perceptDeviceStatusValue->setText(QStringLiteral("异常"));
    if (perceptStateValue)
        perceptStateValue->setText(errorMessage);
    m_perceptState = ModuleState::Error;
    setHomeModuleStatus(homePerceptStatusValue,
                        homePerceptSummaryStatusValue,
                        QStringLiteral("设备异常"));
    updateSystemStatus();

    qCritical().noquote() << "[Percept System] Error:" << errorMessage;
}

/* 更新最近一次抓拍信息，并从已落盘文件生成界面预览。 */
void MainWindow::onSnapshotSaved(const QString &filePath) {
    const QDateTime savedAt = QDateTime::currentDateTime();
    if (perceptStateValue)
        perceptStateValue->setText(QStringLiteral("抓拍保存成功"));
    if (lastSnapshotTimeValue)
        lastSnapshotTimeValue->setText(
            savedAt.toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")));
    if (lastSnapshotPathValue)
        lastSnapshotPathValue->setText(filePath);
    m_perceptState = ModuleState::Healthy;
    setHomeModuleStatus(homePerceptStatusValue,
                        homePerceptSummaryStatusValue,
                        QStringLiteral("等待触发"));
    updateSystemStatus();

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
void MainWindow::onSnapshotFailed(const QString &reason,
                                  const QString &filePath) {
    if (perceptStateValue)
        perceptStateValue->setText(
            QStringLiteral("抓拍失败：%1").arg(reason));
    if (lastSnapshotTimeValue)
        lastSnapshotTimeValue->setText(
            QDateTime::currentDateTime().toString(
                QStringLiteral("yyyy-MM-dd HH:mm:ss")));
    if (lastSnapshotPathValue)
        lastSnapshotPathValue->setText(filePath);
    m_perceptState = ModuleState::Error;
    setHomeModuleStatus(homePerceptStatusValue,
                        homePerceptSummaryStatusValue,
                        QStringLiteral("抓拍失败"));
    updateSystemStatus();

    qWarning().noquote()
        << QStringLiteral("[Snapshot] FAILED reason=%1 path=%2")
               .arg(reason, filePath);
}

/* CPU 图表数据更新槽函数 */
void MainWindow::updateCpuChart(double rate) {
    rate = qBound(0.0, rate, 100.0);
    /* 固定保留最近 50 个采样点，每次左移后把新值放到 x=49。 */
    cpuBuffer.removeFirst();
    for (int i = 0; i < cpuBuffer.size(); i++)
        cpuBuffer[i].setX(i);
    cpuBuffer.append(QPointF(49, rate));
    cpuSeries->replace(cpuBuffer);
}

/* 内存图表数据更新槽函数 */
void MainWindow::updateMemChart(double rate) {
    rate = qBound(0.0, rate, 100.0);
    /* 三条趋势曲线使用相同的 50 秒滑动窗口。 */
    memBuffer.removeFirst();
    for (int i = 0; i < memBuffer.size(); i++)
        memBuffer[i].setX(i);
    memBuffer.append(QPointF(49, rate));
    memSeries->replace(memBuffer);
}

/* CMA 图表数据更新槽函数 */
void MainWindow::updateCmaChart(double rate) {
    rate = qBound(0.0, rate, 100.0);
    /* CMA 总量无效时监控对象不会发送该信号，原曲线保持不变。 */
    cmaBuffer.removeFirst();
    for (int i = 0; i < cmaBuffer.size(); i++)
        cmaBuffer[i].setX(i);
    cmaBuffer.append(QPointF(49, rate));
    cmaSeries->replace(cmaBuffer);
}

/* 使用一份完整采样同步刷新内存概览、Buddy 详情和 CMA 状态。 */
void MainWindow::updateMemoryPage(SystemMemorySnapshot snapshot) {
    const atk_mem_snapshot &memory = snapshot.memory;

    m_memoryState = ModuleState::Healthy;
    setHomeModuleStatus(homeMemoryStatusValue,
                        homeMemorySummaryStatusValue,
                        QStringLiteral("每秒采样"));
    updateSystemStatus();

    /* 所有控件都使用同一个采样时间，避免混合不同周期的统计值。 */
    sampleTimeValue->setText(
        snapshot.sampledAt.toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")));

    if (memory.total_ram > 0) {
        /* 防御性限制 available 上界，避免异常快照导致无符号减法下溢。 */
        const quint64 available = qMin(memory.available_ram, memory.total_ram);
        const quint64 used = memory.total_ram - available;
        const int usedPercent = qRound(
            static_cast<double>(used) * 100.0 / static_cast<double>(memory.total_ram));
        memoryUsedValue->setText(formatBytes(used));
        memoryAvailableValue->setText(formatBytes(available));
        memoryUsageBar->setValue(usedPercent);
        memoryUsageBar->setFormat(
            QStringLiteral("已用 %1 / %2（%3%）")
                .arg(formatBytes(used))
                .arg(formatBytes(memory.total_ram))
                .arg(usedPercent));
    }

    cmaAvailableValue->setText(formatBytes(memory.cma_free));
    if (snapshot.cmaTotalValid && snapshot.cmaRateValid) {
        /* CMA 已用量由总量减空闲量得到，驱动本身只提供空闲统计。 */
        const quint64 cmaFree = qMin(static_cast<quint64>(memory.cma_free),
                                     snapshot.cmaTotalBytes);
        const quint64 cmaUsed = snapshot.cmaTotalBytes - cmaFree;
        const int cmaPercent = qRound(snapshot.cmaRate);
        cmaUsedValue->setText(formatBytes(cmaUsed));
        cmaUsageBar->setValue(cmaPercent);
        cmaUsageBar->setFormat(
            QStringLiteral("已用 %1 / %2（%3%）")
                .arg(formatBytes(cmaUsed))
                .arg(formatBytes(snapshot.cmaTotalBytes))
                .arg(snapshot.cmaRate, 0, 'f', 2));
    } else {
        cmaUsedValue->setText(QStringLiteral("不可用"));
        cmaUsageBar->setValue(0);
        cmaUsageBar->setFormat(QStringLiteral("CMA 总量不可用"));
    }

    const quint64 systemMaxOrderBlocks =
        countBlocksAtOrder(memory, memory.system_max_order);
    /* 最大 order 的块数跨所有已采集 zone 汇总，用于观察同阶改善。 */
    systemBuddyValue->setText(
        QStringLiteral("order %1，%2，该 order 空闲块 %3 个")
            .arg(formatOrder(memory.system_max_order))
            .arg(formatBytes(memory.system_max_block_bytes))
            .arg(systemMaxOrderBlocks));

    QStringList zoneSummaries;
    QStringList zoneDetails;
    /* 摘要用于主页面，完整的 order 10～0 分布用于详情页。 */
    for (quint32 zoneIndex = 0; zoneIndex < memory.zone_count; ++zoneIndex) {
        const atk_mem_zone_snapshot &zone = memory.zones[zoneIndex];
        const QString currentZoneName = zoneName(zone);
        zoneSummaries.append(
            QStringLiteral("%1 zone：order %2，%3")
                .arg(currentZoneName)
                .arg(formatOrder(zone.max_order))
                .arg(formatBytes(buddyBlockBytes(zone.max_order))));

        QStringList orderLines;
        for (qint32 order = static_cast<qint32>(ATK_MEM_ORDER_COUNT) - 1;
             order >= 0; --order) {
            orderLines.append(
                QStringLiteral("order %1  |  块大小 %2  |  空闲块 %3 个")
                    .arg(order, 2)
                    .arg(formatBytes(buddyBlockBytes(order)), -10)
                    .arg(zone.nr_free[order]));
        }

        zoneDetails.append(
            QStringLiteral("Node %1 · %2 zone\n最大空闲块：order %3，%4\n%5")
                .arg(zone.node_id)
                .arg(currentZoneName)
                .arg(formatOrder(zone.max_order))
                .arg(formatBytes(buddyBlockBytes(zone.max_order)))
                .arg(orderLines.join(QLatin1Char('\n'))));
    }
    zoneBuddySummaryValue->setText(zoneSummaries.join(QLatin1Char('\n')));
    zoneBuddyValue->setText(zoneDetails.join(QStringLiteral("\n\n")));

    cmaBuddyValue->setText(
        QStringLiteral("order %1，%2")
            .arg(formatOrder(memory.cma_max_order))
            .arg(formatBytes(memory.cma_max_block_bytes)));
    /* 无空闲 CMA 时指数按驱动定义显示为 100%，并明确其特殊含义。 */
    cmaFragmentationValue->setText(
        memory.cma_free == 0
            ? QStringLiteral("CMA 碎片化指数：100% （无空闲 CMA）")
            : QStringLiteral("CMA 碎片化指数：%1%")
                  .arg(memory.cma_frag_index));

    hasMemorySnapshot = true;
    /* 整理进行中保持按钮锁定，其余情况下首份快照到达后即可操作。 */
    compactMemoryButton->setEnabled(!compactionPending);
    if (!compactionPending && compactionStatusValue->text() == QStringLiteral("等待首次内存采样"))
        compactionStatusValue->setText(QStringLiteral("可以执行物理内存整理"));
}

/* 锁定整理按钮并将一次整理请求投递到监控线程。 */
void MainWindow::requestGlobalCompaction() {
    /* UI 状态先切换为处理中，防止连续点击排入多个整理请求。 */
    compactionPending = true;
    compactMemoryButton->setEnabled(false);
    compactionStatusValue->setText(QStringLiteral("正在执行物理内存整理…"));
    emit globalCompactionRequested();
}

/* 记录整理命令已写入成功，界面随后等待下一份有效采样。 */
void MainWindow::onCompactionSubmitted(SystemMemorySnapshot beforeSnapshot) {
    /* 基线由 SystemMonitor 内部保存，此槽只更新用户可见状态。 */
    Q_UNUSED(beforeSnapshot)
    compactionSummaryValue->setText(QStringLiteral("等待整理后的有效采样"));
    compactionStatusValue->setText(QStringLiteral("已提交内存整理请求"));
    compactionOrderDetailsValue->setText(QStringLiteral("等待整理后的有效采样"));
    lastCompactionTimeValue->setText(
        QDateTime::currentDateTime().toString(
            QStringLiteral("yyyy-MM-dd HH:mm:ss")));
}

/* 对比整理前后快照，更新连续块摘要与各 zone 的 order 变化。 */
void MainWindow::onCompactionFinished(SystemMemorySnapshot beforeSnapshot,
                                      SystemMemorySnapshot afterSnapshot) {
    const atk_mem_snapshot &before = beforeSnapshot.memory;
    const atk_mem_snapshot &after = afterSnapshot.memory;
    const quint64 beforeMaxOrderBlocks =
        countBlocksAtOrder(before, before.system_max_order);
    const quint64 afterMaxOrderBlocks =
        countBlocksAtOrder(after, after.system_max_order);

    /*
     * 最高 order 上升，或最高 order 不变且同阶块数增加时，界面标记为改善。
     * 实际高阶分配结果仍由申请时的内存状态决定。
     */
    const bool orderImproved = after.system_max_order > before.system_max_order;
    const bool blockCountImproved =
        after.system_max_order == before.system_max_order && afterMaxOrderBlocks > beforeMaxOrderBlocks;

    const QString summary = orderImproved || blockCountImproved
                                ? QStringLiteral("物理内存连续性指标有所改善")
                                : QStringLiteral("整理后暂未观察到高阶空闲块改善");

    compactionStatusValue->setText(summary);
    compactionSummaryValue->setText(
        QStringLiteral("系统最大连续块：%1（order %2）→ %3（order %4）\n"
                       "最高阶空闲块：%5 → %6\n"
                       "CMA 最大连续块：%7（order %8）→ %9（order %10）\n"
                       "CMA 碎片化指数：%11% → %12%")
            .arg(formatBytes(before.system_max_block_bytes))
            .arg(formatOrder(before.system_max_order))
            .arg(formatBytes(after.system_max_block_bytes))
            .arg(formatOrder(after.system_max_order))
            .arg(beforeMaxOrderBlocks)
            .arg(afterMaxOrderBlocks)
            .arg(formatBytes(before.cma_max_block_bytes))
            .arg(formatOrder(before.cma_max_order))
            .arg(formatBytes(after.cma_max_block_bytes))
            .arg(formatOrder(after.cma_max_order))
            .arg(before.cma_frag_index)
            .arg(after.cma_frag_index));
    /* 详情页保留每个 zone、每个 order 的原始前后数量，便于人工判断。 */
    compactionOrderDetailsValue->setText(zoneOrderDelta(before, after));

    compactionPending = false;
    compactMemoryButton->setEnabled(hasMemorySnapshot);
}

/* 解除整理中的界面状态并显示监控线程返回的失败原因。 */
void MainWindow::onCompactionFailed(const QString &errorMessage) {
    compactionPending = false;
    compactMemoryButton->setEnabled(hasMemorySnapshot);
    compactionStatusValue->setText(
        QStringLiteral("内存整理请求失败：%1").arg(errorMessage));
    compactionSummaryValue->setText(QStringLiteral("本次整理未生成结果"));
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

QChart *createAreaChart(QLineSeries *series, QString title, QColor color,
                        QList<QPointF> &buffer) {
    QChart *chart = new QChart();

    /* 下边界固定为 y=0，与实时曲线共同闭合出填充区域。 */
    QLineSeries *lowerSeries = new QLineSeries();
    for (int i = 0; i < 50; i++) {
        series->append(i, 0);
        lowerSeries->append(i, 0);
        buffer.append(QPointF(i, 0));
    }

    QAreaSeries *area = new QAreaSeries(series, lowerSeries);
    area->setName(title);

    /* 使用低饱和度填充，保持浅色工程界面的可读性。 */
    QLinearGradient gradient(QPointF(0, 0), QPointF(0, 1));
    gradient.setColorAt(0.0, QColor(color.red(), color.green(), color.blue(), 255));
    gradient.setColorAt(1.0, QColor(color.red(), color.green(), color.blue(), 80));
    gradient.setCoordinateMode(QGradient::ObjectBoundingMode);
    area->setBrush(gradient);

    QPen pen(color);
    pen.setWidth(2);
    area->setPen(pen);

    chart->addSeries(area);
    chart->setTitle(title);
    chart->setTitleFont(QFont("Microsoft YaHei", 18, QFont::DemiBold));
    chart->setTitleBrush(QColor(42, 40, 39));
    chart->setBackgroundVisible(false);
    chart->legend()->hide();
    chart->createDefaultAxes();

    /* 使用率统一按百分比显示，纵轴固定为 0～100 避免自动缩放造成误判。 */
    if (!chart->axes(Qt::Vertical).isEmpty()) {
        QAbstractAxis *axisY = chart->axes(Qt::Vertical).first();
        axisY->setRange(0, 100);
        axisY->setLabelsColor(QColor(104, 92, 86));
        axisY->setLabelsFont(QFont("Microsoft YaHei", 11));
        QPen gridPen(QColor(220, 203, 194));
        gridPen.setStyle(Qt::DotLine);
        axisY->setGridLinePen(gridPen);
    }

    if (!chart->axes(Qt::Horizontal).isEmpty()) {
        QAbstractAxis *axisX = chart->axes(Qt::Horizontal).first();
        axisX->setRange(0, 49);
        axisX->setVisible(false); /* 隐藏 X 轴 */
    }

    chart->layout()->setContentsMargins(0, 0, 0, 0);
    chart->setBackgroundRoundness(0);
    chart->setMargins(QMargins(0, 0, 0, 0));

    return chart;
}

/* 创建系统首页、各业务页面、Buddy 详情页和资源趋势图。 */
void MainWindow::initPages() {
    /* 1. 初始化 CPU、系统内存和 CMA 趋势图 */
    cpuSeries = new QLineSeries();
    cpuChart = createAreaChart(cpuSeries, "CPU", QColor(239, 90, 60), cpuBuffer);

    memSeries = new QLineSeries();
    memChart = createAreaChart(memSeries, QStringLiteral("系统内存"),
                               QColor(205, 96, 66), memBuffer);

    cmaSeries = new QLineSeries();
    cmaChart = createAreaChart(cmaSeries, "CMA", QColor(177, 104, 82), cmaBuffer);

    /* 三张图复用渲染参数，各自维护数据序列和配色。 */
    auto setupView = [](QChartView *view, QChart *chart) {
        view->setChart(chart);
        view->setRenderHint(QPainter::Antialiasing);
        view->setMinimumHeight(260);
        view->setStyleSheet(QStringLiteral(
            "background: white; border: 1px solid #eaded8; border-radius: 12px;"));
    };

    chartViewCpu = new QChartView();
    setupView(chartViewCpu, cpuChart);
    chartViewMem = new QChartView();
    setupView(chartViewMem, memChart);
    chartViewCma = new QChartView();
    setupView(chartViewCma, cmaChart);

    /* 页面切换只改变当前显示内容，不负责业务线程的启动和停止。 */
    pageStack = new QStackedWidget(this);
    setCentralWidget(pageStack);

    /* 定义系统首页和后续业务页面共用的基础风格。 */
    const QString pageStyle = QStringLiteral(
        "QStackedWidget { background: #fffdfb; }"
        "QWidget#homePage, QWidget#videoPage, QWidget#perceptPage, "
        "QWidget#memoryPage, QWidget#buddyDetailsPage, QWidget#schedulerPage "
        "{ background: #fffdfb; color: #252322; }"
        "QScrollArea { background: transparent; border: none; }"
        "QScrollBar:vertical { background: #f4ece7; width: 16px; margin: 0; }"
        "QScrollBar::handle:vertical { background: #d7b7a8; "
        "border-radius: 8px; min-height: 100px; }"
        "QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical "
        "{ height: 0; }"
        "QGroupBox { color: #252322; background: white; border: 2px solid #d9b9aa; "
        "border-radius: 14px; margin-top: 30px; padding-top: 22px; "
        "font-size: 32px; font-weight: 600; }"
        "QGroupBox::title { subcontrol-origin: margin; left: 24px; padding: 0 10px; "
        "background: #fffdfb; }"
        "QLabel { color: #35302d; font-size: 26px; }"
        "QPushButton { min-height: 88px; color: #342f2c; background: white; "
        "border: 1px solid #ddc9bf; border-radius: 10px; "
        "font-size: 28px; font-weight: 600; padding: 8px 24px; }"
        "QPushButton:pressed { background: #fff0e9; "
        "border-color: #ef5a3c; }"
        "QPushButton:disabled { color: #a79c96; background: #f1ece9; "
        "border-color: #ded5d0; }"
        "QProgressBar { min-height: 62px; border: none; border-radius: 12px; "
        "background: #eee5e0; color: #2f2b29; font-size: 25px; "
        "font-weight: 600; text-align: center; }"
        "QProgressBar::chunk { border-radius: 12px; background: #ef5a3c; }");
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

    homeSystemStatusValue = new QLabel(QStringLiteral("●  系统初始化中"));
    homeSystemStatusValue->setStyleSheet(QStringLiteral(
        "color: #b26b2f; font-size: 24px; font-weight: 600;"));

    homeHeaderLayout->addWidget(brandMark);
    homeHeaderLayout->addSpacing(18);
    homeHeaderLayout->addWidget(brandTitle);
    homeHeaderLayout->addStretch(1);
    homeHeaderLayout->addWidget(homeSystemStatusValue);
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

    /* 首页摘要集中展示三个业务模块和调度策略的当前状态。 */
    QFrame *statusStrip = new QFrame();
    statusStrip->setStyleSheet(QStringLiteral(
        "QFrame { background: #fff3ed; border: 1px solid #f0d4c7; "
        "border-radius: 12px; }"));
    QHBoxLayout *statusLayout = new QHBoxLayout(statusStrip);
    statusLayout->setContentsMargins(16, 16, 16, 16);
    statusLayout->setSpacing(0);
    auto addHomeStatus = [statusLayout](const QString &caption,
                                        const QString &initialValue,
                                        QLabel **valueTarget) {
        QFrame *item = new QFrame();
        item->setStyleSheet(QStringLiteral(
            "QFrame { background: transparent; border: none; }"));
        QVBoxLayout *itemLayout = new QVBoxLayout(item);
        itemLayout->setContentsMargins(10, 8, 10, 8);
        QLabel *captionLabel = new QLabel(caption);
        captionLabel->setAlignment(Qt::AlignCenter);
        captionLabel->setStyleSheet(QStringLiteral(
            "color: #5e514b; font-size: 29px; font-weight: 600;"));
        QLabel *valueLabel = new QLabel(initialValue);
        valueLabel->setAlignment(Qt::AlignCenter);
        valueLabel->setStyleSheet(QStringLiteral(
            "color: #302d2b; font-size: 25px; font-weight: 500;"));
        itemLayout->addWidget(captionLabel);
        itemLayout->addWidget(valueLabel);
        statusLayout->addWidget(item, 1);
        if (valueTarget)
            *valueTarget = valueLabel;
    };
    addHomeStatus(QStringLiteral("视频链路"), QStringLiteral("初始化中"),
                  &homeVideoSummaryStatusValue);
    addHomeStatus(QStringLiteral("内存采样"), QStringLiteral("等待采样"),
                  &homeMemorySummaryStatusValue);
    addHomeStatus(QStringLiteral("触发设备"), QStringLiteral("初始化中"),
                  &homePerceptSummaryStatusValue);
#if CPU_AFFINITY_ENABLED
    addHomeStatus(QStringLiteral("调度策略"), QStringLiteral("已启用"), nullptr);
#else
    addHomeStatus(QStringLiteral("调度策略"), QStringLiteral("未启用"), nullptr);
#endif
    homeLayout->addWidget(statusStrip);

    /* 创建视频和感知两个业务模块入口。 */
    const ModuleCard videoCard = createModuleCard(
        QStringLiteral("零拷贝视频链路"),
        QStringLiteral("初始化中"));
    homeVideoStatusValue = videoCard.statusLabel;
    const ModuleCard perceptCard = createModuleCard(
        QStringLiteral("感知抓拍"),
        QStringLiteral("初始化中"));
    homePerceptStatusValue = perceptCard.statusLabel;
    const ModuleCard memoryCard = createModuleCard(
        QStringLiteral("内存监控与整理"),
        QStringLiteral("初始化中"));
    homeMemoryStatusValue = memoryCard.statusLabel;
#if CPU_AFFINITY_ENABLED
    const ModuleCard schedulerCard = createModuleCard(
        QStringLiteral("调度信息"),
        QStringLiteral("策略已启用"));
#else
    const ModuleCard schedulerCard = createModuleCard(
        QStringLiteral("调度信息"),
        QStringLiteral("策略未启用"));
#endif

    QGridLayout *moduleGrid = new QGridLayout();
    moduleGrid->setContentsMargins(0, 0, 0, 0);
    moduleGrid->setHorizontalSpacing(22);
    moduleGrid->setVerticalSpacing(22);
    moduleGrid->addWidget(videoCard.frame, 0, 0);
    moduleGrid->addWidget(perceptCard.frame, 0, 1);
    moduleGrid->addWidget(memoryCard.frame, 1, 0);
    moduleGrid->addWidget(schedulerCard.frame, 1, 1);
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

    /* 9. 创建只读调度信息页面。 */
    schedulerPage = new QWidget(pageStack);
    schedulerPage->setObjectName(QStringLiteral("schedulerPage"));
    QVBoxLayout *schedulerPageLayout = new QVBoxLayout(schedulerPage);
    schedulerPageLayout->setContentsMargins(0, 0, 0, 0);
    schedulerPageLayout->setSpacing(0);
    QPushButton *schedulerBackButton = nullptr;
    schedulerPageLayout->addWidget(
        createAppBar(QStringLiteral("调度信息"), &schedulerBackButton));

    QScrollArea *schedulerScroll = new QScrollArea(schedulerPage);
    schedulerScroll->setWidgetResizable(true);
    schedulerScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    QWidget *schedulerContent = new QWidget();
    schedulerContent->setStyleSheet(QStringLiteral("background: #fbf8f5;"));
    QVBoxLayout *schedulerLayout = new QVBoxLayout(schedulerContent);
    schedulerLayout->setContentsMargins(24, 16, 24, 36);
    schedulerLayout->setSpacing(22);

    /* 9.1 按 RK3588 的四个 A55 与四个 A76 核心展示静态拓扑。 */
    QGroupBox *topologyGroup = new QGroupBox(QStringLiteral("RK3588 CPU 拓扑"));
    QVBoxLayout *topologyLayout = new QVBoxLayout(topologyGroup);
    topologyLayout->setContentsMargins(24, 34, 24, 24);
    topologyLayout->setSpacing(16);
    QGridLayout *coreGrid = new QGridLayout();
    coreGrid->setHorizontalSpacing(12);
    coreGrid->setVerticalSpacing(12);
    auto createCoreLabel = [](int core, const QString &architecture,
                              bool bigCore) {
        QLabel *label = new QLabel(
            QStringLiteral("CPU%1\n%2").arg(core).arg(architecture));
        label->setAlignment(Qt::AlignCenter);
        label->setMinimumHeight(104);
        label->setStyleSheet(bigCore
                                 ? QStringLiteral(
                                       "color: #963f2d; background: #ffe8dd; border-radius: 9px; "
                                       "font-size: 24px; font-weight: 600;")
                                 : QStringLiteral(
                                       "color: #625852; background: #f3ece8; border-radius: 9px; "
                                       "font-size: 24px; font-weight: 600;"));
        return label;
    };
    for (int core = 0; core < 4; ++core)
        coreGrid->addWidget(createCoreLabel(core, QStringLiteral("A55"), false),
                            0, core);
    for (int core = 4; core < 8; ++core)
        coreGrid->addWidget(createCoreLabel(core, QStringLiteral("A76"), true),
                            1, core - 4);
    topologyLayout->addLayout(coreGrid);
    schedulerLayout->addWidget(topologyGroup);

    /* 9.2 展示编译进应用的线程职责与亲和性分配，不在此页面修改策略。 */
    QGroupBox *affinityGroup = new QGroupBox(QStringLiteral("线程亲和性配置"));
    QVBoxLayout *affinityLayout = new QVBoxLayout(affinityGroup);
    affinityLayout->setContentsMargins(24, 34, 24, 24);
    affinityLayout->setSpacing(0);
    auto addAffinityRow = [affinityLayout](const QString &threadName,
                                           const QString &role,
                                           const QString &cores) {
        QFrame *row = new QFrame();
        row->setStyleSheet(QStringLiteral(
            "QFrame { background: white; border-bottom: 1px solid #eee2dc; }"));
        QHBoxLayout *rowLayout = new QHBoxLayout(row);
        rowLayout->setContentsMargins(10, 16, 10, 16);
        QVBoxLayout *textLayout = new QVBoxLayout();
        QLabel *nameLabel = new QLabel(threadName);
        nameLabel->setStyleSheet(QStringLiteral(
            "color: #302d2b; font-size: 27px; font-weight: 600; border: none;"));
        QLabel *roleLabel = new QLabel(role);
        roleLabel->setStyleSheet(QStringLiteral(
            "color: #85776f; font-size: 21px; border: none;"));
        textLayout->addWidget(nameLabel);
        textLayout->addWidget(roleLabel);
        QLabel *coreLabel = new QLabel(cores);
        coreLabel->setStyleSheet(QStringLiteral(
            "color: #9c422f; background: #fff0e9; border-radius: 7px; "
            "font-size: 23px; font-weight: 600; padding: 9px 14px;"));
        rowLayout->addLayout(textLayout, 1);
        rowLayout->addWidget(coreLabel);
        affinityLayout->addWidget(row);
    };
    addAffinityRow(QStringLiteral("Main_UI"),
                   QStringLiteral("界面渲染与交互"), QStringLiteral("CPU7"));
    addAffinityRow(QStringLiteral("Thread_Video"),
                   QStringLiteral("V4L2 采集与 RGA 转换"), QStringLiteral("CPU6"));
    addAffinityRow(QStringLiteral("Thread_Percept"),
                   QStringLiteral("GPIO 事件等待"), QStringLiteral("CPU0–3"));
    addAffinityRow(QStringLiteral("Thread_Snapshot"),
                   QStringLiteral("JPEG 编码与保存"), QStringLiteral("CPU0–3"));
    addAffinityRow(QStringLiteral("Thread_Monitor"),
                   QStringLiteral("系统内存采样"), QStringLiteral("CPU0–3"));
    schedulerLayout->addWidget(affinityGroup);

    QLabel *schedulerNote = new QLabel(QStringLiteral(
        "本页面展示应用当前配置的调度策略，不提供运行时修改亲和性、优先级或调度策略的控件。"));
    schedulerNote->setWordWrap(true);
    schedulerNote->setStyleSheet(QStringLiteral(
        "color: #6f625b; background: #faf3ef; border-left: 5px solid #ef5a3c; "
        "font-size: 22px; padding: 16px 20px;"));
    schedulerLayout->addWidget(schedulerNote);
    schedulerLayout->addStretch(1);
    schedulerScroll->setWidget(schedulerContent);
    schedulerPageLayout->addWidget(schedulerScroll, 1);
    pageStack->addWidget(schedulerPage);

    connect(perceptCard.button, &QPushButton::clicked,
            this, [this]() {
                pageStack->setCurrentWidget(perceptPage);
            });
    connect(perceptBackButton, &QPushButton::clicked,
            this, [this]() {
                pageStack->setCurrentWidget(homePage);
            });
    connect(schedulerCard.button, &QPushButton::clicked, this, [this]() {
        pageStack->setCurrentWidget(schedulerPage);
    });
    connect(schedulerBackButton, &QPushButton::clicked, this, [this]() {
        pageStack->setCurrentWidget(homePage);
    });

    auto createMemoryValue = []() {
        QLabel *value = new QLabel();
        value->setStyleSheet(QStringLiteral(
            "color: #35302d; background: white; border: 1px solid #e1c9bd; "
            "border-radius: 8px; font-size: 25px; padding: 12px;"));
        return value;
    };

    /* 6. 创建内存监控主页面。 */
    memoryPage = new QWidget(pageStack);
    memoryPage->setObjectName(QStringLiteral("memoryPage"));
    QVBoxLayout *memoryPageLayout = new QVBoxLayout(memoryPage);
    memoryPageLayout->setContentsMargins(0, 0, 0, 0);
    memoryPageLayout->setSpacing(0);

    QPushButton *memoryBackButton = nullptr;
    QFrame *memoryAppBar = createAppBar(QStringLiteral("内存"), &memoryBackButton);
    QLabel *refreshLabel = new QLabel(QStringLiteral("每 1 秒更新"), memoryAppBar);
    refreshLabel->setStyleSheet(QStringLiteral(
        "color: #8a7469; font-size: 24px; font-weight: 500;"));
    static_cast<QHBoxLayout *>(memoryAppBar->layout())->addWidget(refreshLabel);
    memoryPageLayout->addWidget(memoryAppBar);

    /* 内容高度超过竖屏时只允许纵向滚动，避免页面出现横向偏移。 */
    QScrollArea *memoryScroll = new QScrollArea(memoryPage);
    memoryScroll->setWidgetResizable(true);
    memoryScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    QWidget *memoryContent = new QWidget();
    memoryContent->setStyleSheet(QStringLiteral("background: #fbf8f5;"));
    QVBoxLayout *memoryLayout = new QVBoxLayout(memoryContent);
    memoryLayout->setContentsMargins(24, 12, 24, 36);
    memoryLayout->setSpacing(22);

    /* 6.1 系统内存概览。 */
    QGroupBox *overviewGroup = new QGroupBox(QStringLiteral("内存概览"));
    QVBoxLayout *overviewLayout = new QVBoxLayout(overviewGroup);
    overviewLayout->setContentsMargins(24, 30, 24, 24);
    overviewLayout->setSpacing(18);

    memoryUsageBar = new QProgressBar();
    memoryUsageBar->setRange(0, 100);
    memoryUsageBar->setValue(0);
    memoryUsageBar->setFormat(QStringLiteral("等待首次采样"));
    overviewLayout->addWidget(memoryUsageBar);

    QGridLayout *overviewGrid = new QGridLayout();
    overviewGrid->setHorizontalSpacing(24);
    overviewGrid->setVerticalSpacing(14);

    memoryUsedValue = createMemoryValue();
    memoryAvailableValue = createMemoryValue();
    sampleTimeValue = createMemoryValue();

    /* 把标题和值包装成统一的指标卡片。 */
    auto addMetric = [](QGridLayout *grid, int row, int column,
                        const QString &caption, QLabel *value) {
        QFrame *metric = new QFrame();
        metric->setStyleSheet(QStringLiteral(
            "QFrame { background: #fff6f1; border: 1px solid #dfc5b8; "
            "border-radius: 10px; }"));
        QVBoxLayout *metricLayout = new QVBoxLayout(metric);
        metricLayout->setContentsMargins(18, 14, 18, 14);
        QLabel *captionLabel = new QLabel(caption);
        captionLabel->setStyleSheet(QStringLiteral(
            "color: #85756d; font-size: 23px; font-weight: 500; border: none;"));
        value->setStyleSheet(value->styleSheet() + QStringLiteral(" border: none;"));
        metricLayout->addWidget(captionLabel);
        metricLayout->addWidget(value);
        grid->addWidget(metric, row, column);
    };

    addMetric(overviewGrid, 0, 0, QStringLiteral("已用内存"), memoryUsedValue);
    addMetric(overviewGrid, 0, 1, QStringLiteral("可用内存"), memoryAvailableValue);
    overviewLayout->addLayout(overviewGrid);
    QHBoxLayout *sampleLayout = new QHBoxLayout();
    QLabel *sampleCaption = new QLabel(QStringLiteral("最近采样"));
    sampleCaption->setStyleSheet(QStringLiteral("color: #8a7b73; font-size: 23px;"));
    sampleLayout->addWidget(sampleCaption);
    sampleLayout->addStretch(1);
    sampleLayout->addWidget(sampleTimeValue);
    overviewLayout->addLayout(sampleLayout);
    memoryLayout->addWidget(overviewGroup);

    /* 6.2 CPU 和系统内存趋势。 */
    QGroupBox *trendGroup = new QGroupBox(QStringLiteral("系统资源趋势"));
    QVBoxLayout *trendLayout = new QVBoxLayout(trendGroup);
    trendLayout->setContentsMargins(20, 30, 20, 20);
    trendLayout->setSpacing(18);
    trendLayout->addWidget(chartViewCpu);
    trendLayout->addWidget(chartViewMem);
    memoryLayout->addWidget(trendGroup);

    /* 6.3 Buddy 连续性摘要。 */
    QGroupBox *continuityGroup = new QGroupBox(QStringLiteral("物理内存连续性"));
    QVBoxLayout *continuityLayout = new QVBoxLayout(continuityGroup);
    continuityLayout->setContentsMargins(24, 32, 24, 24);
    continuityLayout->setSpacing(16);

    systemBuddyValue = createMemoryValue();
    zoneBuddySummaryValue = createMemoryValue();
    zoneBuddySummaryValue->setWordWrap(true);

    continuityLayout->addWidget(new QLabel(QStringLiteral("系统最大 Buddy 块")));
    continuityLayout->addWidget(systemBuddyValue);
    continuityLayout->addWidget(zoneBuddySummaryValue);
    /* 主页面显示最大块摘要，独立详情页展示完整 order 分布。 */
    QPushButton *buddyDetailsButton = new QPushButton(QStringLiteral("查看各阶详情"));
    continuityLayout->addWidget(buddyDetailsButton);
    memoryLayout->addWidget(continuityGroup);

    /* 6.4 CMA 使用率与连续性。 */
    QGroupBox *cmaGroup = new QGroupBox(QStringLiteral("CMA 状态"));
    QVBoxLayout *cmaLayout = new QVBoxLayout(cmaGroup);
    cmaLayout->setContentsMargins(24, 32, 24, 24);
    cmaLayout->setSpacing(16);

    cmaUsageBar = new QProgressBar();
    cmaUsageBar->setRange(0, 100);
    cmaUsageBar->setValue(0);
    cmaUsageBar->setFormat(QStringLiteral("等待首次采样"));
    cmaLayout->addWidget(cmaUsageBar);

    QGridLayout *cmaGrid = new QGridLayout();
    cmaGrid->setHorizontalSpacing(24);
    cmaGrid->setVerticalSpacing(14);
    cmaUsedValue = createMemoryValue();
    cmaAvailableValue = createMemoryValue();
    addMetric(cmaGrid, 0, 0, QStringLiteral("CMA 已用"), cmaUsedValue);
    addMetric(cmaGrid, 0, 1, QStringLiteral("CMA 可用"), cmaAvailableValue);
    cmaLayout->addLayout(cmaGrid);
    cmaLayout->addWidget(chartViewCma);

    cmaBuddyValue = createMemoryValue();
    cmaFragmentationValue = createMemoryValue();
    cmaLayout->addWidget(new QLabel(QStringLiteral("最大 MIGRATE_CMA Buddy 块")));
    cmaLayout->addWidget(cmaBuddyValue);
    cmaLayout->addWidget(cmaFragmentationValue);
    QLabel *cmaNote = new QLabel(QStringLiteral(
        "最大 Buddy 块和碎片化指数仅用于连续性趋势观察，"
        "不代表某次 CMA 申请一定成功或失败。"));
    cmaNote->setWordWrap(true);
    cmaNote->setStyleSheet(QStringLiteral("color: #7c706a; font-size: 22px;"));
    cmaLayout->addWidget(cmaNote);
    memoryLayout->addWidget(cmaGroup);

    /* 6.5 物理内存整理工具及最近一次结果。 */
    QGroupBox *toolsGroup = new QGroupBox(QStringLiteral("高级工具"));
    QVBoxLayout *toolsLayout = new QVBoxLayout(toolsGroup);
    toolsLayout->setContentsMargins(24, 32, 24, 24);
    toolsLayout->setSpacing(16);

    compactMemoryButton = new QPushButton(QStringLiteral("物理内存整理"));
    /* 首份有效快照到达前禁用整理，避免缺少可比较的基线。 */
    compactMemoryButton->setEnabled(false);
    compactMemoryButton->setStyleSheet(QStringLiteral(
        "QPushButton { min-height: 108px; color: white; background: #ef5a3c; "
        "border: none; border-radius: 10px; font-size: 31px; font-weight: 600; }"
        "QPushButton:pressed { background: #d9482f; }"
        "QPushButton:disabled { background: #d8cfca; color: #918680; }"));
    connect(compactMemoryButton, &QPushButton::clicked,
            this, &MainWindow::requestGlobalCompaction);

    compactionStatusValue = createMemoryValue();
    compactionStatusValue->setWordWrap(true);
    compactionStatusValue->setSizePolicy(QSizePolicy::Ignored,
                                         QSizePolicy::Preferred);
    lastCompactionTimeValue = createMemoryValue();
    compactionSummaryValue = createMemoryValue();
    compactionStatusValue->setText(QStringLiteral("等待首次内存采样"));
    lastCompactionTimeValue->setText(QStringLiteral("尚未执行"));
    compactionSummaryValue->setText(QStringLiteral("尚无整理结果"));
    compactionSummaryValue->setWordWrap(true);

    toolsLayout->addWidget(compactMemoryButton);
    toolsLayout->addWidget(compactionStatusValue);
    toolsLayout->addWidget(new QLabel(QStringLiteral("最近整理时间")));
    toolsLayout->addWidget(lastCompactionTimeValue);
    toolsLayout->addWidget(new QLabel(QStringLiteral("最近整理结果")));
    toolsLayout->addWidget(compactionSummaryValue);
    QLabel *toolsNote = new QLabel(QStringLiteral(
        "每次点击只执行一次整理；整理后继续观察高阶空闲块变化。"));
    toolsNote->setWordWrap(true);
    toolsNote->setStyleSheet(QStringLiteral("color: #7c706a; font-size: 22px;"));
    toolsLayout->addWidget(toolsNote);
    memoryLayout->addWidget(toolsGroup);
    memoryLayout->addStretch(1);

    memoryScroll->setWidget(memoryContent);
    memoryPageLayout->addWidget(memoryScroll, 1);
    pageStack->addWidget(memoryPage);

    /* 7. 创建 Buddy 详情页，按 zone 展示完整 order 分布。 */
    buddyDetailsPage = new QWidget(pageStack);
    buddyDetailsPage->setObjectName(QStringLiteral("buddyDetailsPage"));
    QVBoxLayout *detailsPageLayout = new QVBoxLayout(buddyDetailsPage);
    detailsPageLayout->setContentsMargins(0, 0, 0, 0);
    detailsPageLayout->setSpacing(0);

    QPushButton *detailsBackButton = nullptr;
    detailsPageLayout->addWidget(
        createAppBar(QStringLiteral("Buddy 各阶详情"), &detailsBackButton));
    QScrollArea *detailsScroll = new QScrollArea(buddyDetailsPage);
    detailsScroll->setWidgetResizable(true);
    QWidget *detailsContent = new QWidget();
    detailsContent->setStyleSheet(QStringLiteral("background: #fbf8f5;"));
    QVBoxLayout *detailsLayout = new QVBoxLayout(detailsContent);
    detailsLayout->setContentsMargins(24, 18, 24, 36);
    detailsLayout->setSpacing(20);
    /* 当前快照与最近一次整理差异分区展示，避免混淆实时值和历史结果。 */
    QGroupBox *detailsGroup = new QGroupBox(
        QStringLiteral("Node 0 各 zone 的 order 10～0 空闲块"));
    QVBoxLayout *detailsGroupLayout = new QVBoxLayout(detailsGroup);
    detailsGroupLayout->setContentsMargins(24, 34, 24, 24);
    zoneBuddyValue = new QLabel(QStringLiteral("等待首次内存采样"));
    zoneBuddyValue->setWordWrap(true);
    zoneBuddyValue->setTextInteractionFlags(Qt::TextSelectableByMouse);
    zoneBuddyValue->setStyleSheet(QStringLiteral(
        "color: #403a37; font-family: monospace; font-size: 25px;"));
    detailsGroupLayout->addWidget(zoneBuddyValue);
    detailsLayout->addWidget(detailsGroup);

    QGroupBox *compactionDetailsGroup = new QGroupBox(
        QStringLiteral("最近一次整理的各阶变化"));
    QVBoxLayout *compactionDetailsLayout = new QVBoxLayout(compactionDetailsGroup);
    compactionDetailsLayout->setContentsMargins(24, 34, 24, 24);
    compactionOrderDetailsValue = new QLabel(QStringLiteral("尚未执行物理内存整理"));
    compactionOrderDetailsValue->setWordWrap(true);
    compactionOrderDetailsValue->setTextInteractionFlags(Qt::TextSelectableByMouse);
    compactionOrderDetailsValue->setStyleSheet(QStringLiteral(
        "color: #403a37; font-family: monospace; font-size: 25px;"));
    compactionDetailsLayout->addWidget(compactionOrderDetailsValue);
    detailsLayout->addWidget(compactionDetailsGroup);
    QLabel *detailsNote = new QLabel(QStringLiteral(
        "块大小按 PAGE_SIZE × 2^order 计算。这里展示的是 Buddy 空闲链表状态，"
        "不能保证后续任意高阶分配一定成功。"));
    detailsNote->setWordWrap(true);
    detailsNote->setStyleSheet(QStringLiteral("color: #7c706a; font-size: 23px;"));
    detailsLayout->addWidget(detailsNote);
    detailsLayout->addStretch(1);
    detailsScroll->setWidget(detailsContent);
    detailsPageLayout->addWidget(detailsScroll, 1);
    pageStack->addWidget(buddyDetailsPage);

    connect(memoryCard.button, &QPushButton::clicked,
            this, [this]() {
                pageStack->setCurrentWidget(memoryPage);
            });
    connect(memoryBackButton, &QPushButton::clicked,
            this, [this]() {
                pageStack->setCurrentWidget(homePage);
            });
    connect(buddyDetailsButton, &QPushButton::clicked,
            this, [this]() {
                pageStack->setCurrentWidget(buddyDetailsPage);
            });
    connect(detailsBackButton, &QPushButton::clicked,
            this, [this]() {
                pageStack->setCurrentWidget(memoryPage);
            });

    homeScroll->setWidget(homeContent);
    homePageLayout->addWidget(homeScroll, 1);

    /* 首页及各业务页面共用同一页面栈，启动后默认显示首页。 */
    pageStack->addWidget(homePage);
    pageStack->setCurrentWidget(homePage);
}
