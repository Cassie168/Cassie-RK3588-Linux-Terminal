#ifndef SYSTEMMONITOR_H
#define SYSTEMMONITOR_H

#include "driver/mem_monitor/mem_monitor_uapi.h"

#include <QDateTime>
#include <QMetaType>
#include <QObject>
#include <QString>

class QTimer;

/*
 * Qt 层的单次完整采样。驱动快照保留内核原始计数
 * CmaTotal、采样时间和使用率由用户态在同一次采样中补充。
 */
struct SystemMemorySnapshot {
    struct atk_mem_snapshot memory{};
    quint64 cmaTotalBytes = 0;

    bool cmaTotalValid = false;     // 是否成功读取 CMA 总容量

    QDateTime sampledAt;
    
    double cpuRate = 0.0;
    double memRate = 0.0;
    double cmaRate = 0.0;

    bool cmaRateValid = false;      // 是否成功计算 CMA 使用率
};

Q_DECLARE_METATYPE(SystemMemorySnapshot)

class SystemMonitor : public QObject {
    Q_OBJECT

  public:
    explicit SystemMonitor(QObject *parent = nullptr);
    ~SystemMonitor() override;

  public slots:
    /* 对象移入工作线程后调用；立即采样一次，随后按 1 Hz 运行。 */
    void startMonitoring(int intervalMs = 1000);    // 每秒采样一次
    void stopMonitoring();

    /* 由 UI 按钮以队列连接调用，每次调用只写入一次全局整理接口。 */
    void requestGlobalCompaction();

  signals:
    void memorySnapshotUpdated(SystemMemorySnapshot snapshot);  // 	更新完整内存详情页面
    void cpuRateUpdated(double rate);
    void memRateUpdated(double rate);
    void cmaRateUpdated(double rate);
    void errorOccurred(QString errorMessage);

    /* 整理命令已经成功写入，等待整理后采样 */
    void compactionSubmitted(SystemMemorySnapshot beforeSnapshot);

    /* 已获得整理前后两份快照，可以进行对比 */
    void compactionFinished(SystemMemorySnapshot beforeSnapshot,
                            SystemMemorySnapshot afterSnapshot);
    
    /* 	采集基线或提交整理命令失败 */
    void compactionFailed(QString errorMessage);

  private slots:
    /* 定时器回调：完成一次采样，并处理待配对的整理后快照。 */
    void onTimeout();

  private:
    /* 组合驱动快照、CMA 总量和 CPU 差分计数。 */
    bool collectSnapshot(SystemMemorySnapshot &snapshot);

    /* 	读取内核驱动快照 */
    bool readDriverSnapshot(struct atk_mem_snapshot &snapshot);

    /* 从 /proc/meminfo 提取以字节表示的 CmaTotal。 */
    bool readCmaTotal(quint64 &cmaTotalBytes) const;

    /* 根据 /proc/stat 累计值计算相邻采样区间使用率。 */
    double readCpuRate();

    /* 将完整快照拆分发布给界面的不同显示区域。 */
    void publishSnapshot(const SystemMemorySnapshot &snapshot);

    /* QTimer 与本对象同属监控线程，只在该线程内访问。 */
    QTimer *m_timer = nullptr;
    
    /* CPU 累计计数的上一采样基线。 */
    quint64 m_previousCpuTotal = 0;
    quint64 m_previousCpuIdle = 0;

    /* 驱动描述符在监控线程中打开、读取和关闭。 */
    int m_driverFd = -1;

    /* 记录一次已提交整理与其基线，等待下一份有效周期快照完成配对。 */
    bool m_waitingForAfterSnapshot = false;
    SystemMemorySnapshot m_beforeCompactionSnapshot;
};

#endif // SYSTEMMONITOR_H