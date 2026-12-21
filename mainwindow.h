#ifndef MAINWINDOW_H
#define MAINWINDOW_H

#include <QList>
#include <QMainWindow>
#include <QPointF>
#include <QString>
#include <QtCharts>

#include "systemmonitor.h"

class QFrame;
class QLabel;
class QPushButton;
class QStackedWidget;
class QWidget;
class QProgressBar;
class QPaintEvent;
class QThread;

class SnapshotWorker;
class VideoDisplayWidget;
class VideoWorker;
class PerceptWorker;

QT_BEGIN_NAMESPACE

namespace Ui {
class MainWindow;
}

QT_END_NAMESPACE

// 负责初始化窗口以及界面控件
class MainWindow : public QMainWindow {
    Q_OBJECT

  public:
    explicit MainWindow(QWidget *parent = nullptr);
    ~MainWindow() override;

  signals:
    /* 将用户的一次主动操作投递给内存监控工作线程。 */
    void globalCompactionRequested();

  protected:
    /* 首次绘制后设置 UI 线程名称和 CPU 亲和性。 */
    void paintEvent(QPaintEvent *event) override;

  private slots:
    /* 接收视频线程发布的 DRM 缓冲区索引。 */
    void onVideoFrameReady(int index);

    /* 接收图片保存线程返回的落盘结果。 */
    void onSnapshotSaved(const QString &filePath);
    void onSnapshotFailed(const QString &reason, const QString &filePath);

    /* 将一次有效 GPIO 事件转换为抓拍请求。 */
    void onPerceptTriggered();

    /* 记录触发设备的启动状态和错误。 */
    void onPerceptReady();
    void onPerceptError(const QString &errorMessage);

    /* 更新 CPU、系统内存和 CMA 监控图表。 */
    void updateCpuChart(double rate);
    void updateMemChart(double rate);
    void updateCmaChart(double rate);

    /* 使用同一采样时刻的完整快照更新内存页面。 */
    void updateMemoryPage(SystemMemorySnapshot snapshot);

    /* 处理物理内存整理的用户操作与执行结果。 */
    void requestGlobalCompaction();
    void onCompactionSubmitted(SystemMemorySnapshot beforeSnapshot);
    void onCompactionFinished(SystemMemorySnapshot beforeSnapshot,
                              SystemMemorySnapshot afterSnapshot);
    void onCompactionFailed(const QString &errorMessage);

  private:
    /*
     * 模块卡片同时保存容器、点击按钮和状态标签。
     * 后续模块分别使用它们完成首页布局、页面导航和状态更新。
     */
    struct ModuleCard {
        QFrame *frame = nullptr;       // 加入首页网格布局
        QPushButton *button = nullptr; // 建立页面跳转连接
        QLabel *statusLabel = nullptr; // 由对应模块更新运行状态
    };

    /* Qt Designer 自动生成的界面对象。 */
    Ui::MainWindow *ui = nullptr;

    /*
    MainWindow          主窗口
    │
    └── pageStack       页面管理容器
            │
            └── homePage    首页
                   │
                   ├── 标题
                   ├── 文字
                   ├── 布局
                   └── 其他控件
    */
    /* 系统首页和后续业务页面共用一个页面栈。 */
    QStackedWidget *pageStack = nullptr; // 用来够管理多个页面的容器，同一时间只显示其中一个页面
    QWidget *homePage = nullptr;         // 页面

    /* 创建系统首页和页面栈。 */
    void initPages();

    /* 首页系统总状态和各模块摘要。 */
    QLabel *homeSystemStatusValue = nullptr;
    QLabel *homeVideoSummaryStatusValue = nullptr;
    QLabel *homeMemorySummaryStatusValue = nullptr;
    QLabel *homePerceptSummaryStatusValue = nullptr;

    enum class ModuleState {
        Initializing,
        Healthy,
        Error
    };
    ModuleState m_videoState = ModuleState::Initializing;
    ModuleState m_memoryState = ModuleState::Initializing;
    ModuleState m_perceptState = ModuleState::Initializing;

    /* 同步更新首页摘要和对应模块卡片。 */
    void setHomeModuleStatus(QLabel *cardValue,
                             QLabel *summaryValue,
                             const QString &status);

    /* 根据视频、内存和感知模块状态更新系统总状态。 */
    void updateSystemStatus();

    /* 创建首页使用的模块入口卡片。 */
    ModuleCard createModuleCard(const QString &title,
                                const QString &initialStatus);

    /* 创建业务页面共用的顶部标题栏和返回按钮。 */
    QFrame *createAppBar(const QString &title,
                         QPushButton **backButton);

    /* 首页视频模块状态和独立视频页面。 */
    QLabel *homeVideoStatusValue = nullptr;
    QWidget *videoPage = nullptr;
    VideoDisplayWidget *videoDisplayWidget = nullptr;

    /* 视频采集与处理线程。 */
    QThread *videoThread = nullptr;
    VideoWorker *videoWorker = nullptr;

    /* JPEG 编码与文件保存线程。 */
    QThread *snapshotThread = nullptr;
    SnapshotWorker *snapshotWorker = nullptr;

    /* GPIO 感知事件等待线程。 */
    QThread *perceptThread = nullptr;
    PerceptWorker *perceptWorker = nullptr;

    /* 感知页面及其状态控件。 */
    QWidget *perceptPage = nullptr;
    QWidget *schedulerPage = nullptr;
    QLabel *homePerceptStatusValue = nullptr;
    QLabel *perceptDeviceStatusValue = nullptr;
    QLabel *perceptStateValue = nullptr;
    QLabel *lastTriggerTimeValue = nullptr;
    QLabel *lastSnapshotTimeValue = nullptr;
    QLabel *lastSnapshotPathValue = nullptr;
    QLabel *lastSnapshotPreview = nullptr;

    /* 系统资源监控在独立线程中完成采样和物理内存整理。 */
    QThread *systemMonitorThread = nullptr;
    SystemMonitor *sysMonitor = nullptr;

    /* 内存主页面、Buddy 详情页和首页状态。 */
    QWidget *memoryPage = nullptr;
    QWidget *buddyDetailsPage = nullptr;
    QLabel *homeMemoryStatusValue = nullptr;

    QtCharts::QChart *cpuChart = nullptr;
    QtCharts::QLineSeries *cpuSeries = nullptr;
    QList<QPointF> cpuBuffer;
    QtCharts::QChartView *chartViewCpu = nullptr;

    QtCharts::QChart *memChart = nullptr;
    QtCharts::QLineSeries *memSeries = nullptr;
    QList<QPointF> memBuffer;
    QtCharts::QChartView *chartViewMem = nullptr;

    QtCharts::QChart *cmaChart = nullptr;
    QtCharts::QLineSeries *cmaSeries = nullptr;
    QList<QPointF> cmaBuffer;
    QtCharts::QChartView *chartViewCma = nullptr;

    /* 内存概览。 */
    QLabel *memoryUsedValue = nullptr;
    QLabel *memoryAvailableValue = nullptr;
    QLabel *sampleTimeValue = nullptr;
    QProgressBar *memoryUsageBar = nullptr;

    /* 物理内存连续性与 CMA 状态。 */
    QLabel *systemBuddyValue = nullptr;
    QLabel *zoneBuddySummaryValue = nullptr;
    QLabel *zoneBuddyValue = nullptr;
    QLabel *cmaUsedValue = nullptr;
    QLabel *cmaAvailableValue = nullptr;
    QLabel *cmaBuddyValue = nullptr;
    QLabel *cmaFragmentationValue = nullptr;
    QProgressBar *cmaUsageBar = nullptr;

    /* 物理内存整理工具。 */
    QPushButton *compactMemoryButton = nullptr;
    QLabel *compactionStatusValue = nullptr;
    QLabel *lastCompactionTimeValue = nullptr;
    QLabel *compactionSummaryValue = nullptr;
    QLabel *compactionOrderDetailsValue = nullptr;
    bool hasMemorySnapshot = false;
    bool compactionPending = false;

    /* 首次绘制后只设置一次 UI 线程亲和性。 */
    bool m_uiAffinityApplied = false;
};

#endif // MAINWINDOW_H