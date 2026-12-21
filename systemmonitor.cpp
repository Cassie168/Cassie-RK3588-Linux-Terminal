/*
 * SystemMonitor 在独立 Qt 工作线程中完成周期采样和内存整理。
 * 驱动快照提供内存、Buddy 与 CMA 连续性，procfs 补充 CPU 和 CMA 总量；
 * 采样结果通过信号交给 UI 线程，界面不直接访问内核接口。
 */
#include "systemmonitor.h"
#include "cpuaffinitymanager.h"

#include <QDebug>
#include <QFile>
#include <QList>
#include <QStringList>
#include <QTimer>
#include <QtGlobal>

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

namespace {

constexpr char kMemInfoPath[] = "/proc/meminfo";                     // 获取系统内存统计信息
constexpr char kCpuStatPath[] = "/proc/stat";                        // 获取 CPU 累计运行时间
constexpr char kCompactMemoryPath[] = "/proc/sys/vm/compact_memory"; // 请求内核执行物理内存规整
constexpr char kCompactCommand[] = "1\n";

} // namespace

/* 注册跨线程传递的完整内存信息类型。 */
SystemMonitor::SystemMonitor(QObject *parent)
    : QObject(parent) {
    /* 完整快照需要通过队列连接跨线程传递。 */
    qRegisterMetaType<SystemMemorySnapshot>("SystemMemorySnapshot");
}

/* 关闭仍由监控对象持有的驱动文件描述符。 */
SystemMonitor::~SystemMonitor() {
    if (m_driverFd >= 0) {
        ::close(m_driverFd);
    }
}

/* 在监控线程中打开驱动，立即采样一次并启动周期定时器 */
void SystemMonitor::startMonitoring(int intervalMs) {
    /* 监控和 compact_memory 写入都留在小核，避免占用视频与 UI 大核。 */
    CpuAffinityManager::setThreadName("Thread_Monitor");
    CpuAffinityManager::bindToCores({ 0, 1, 2, 3 });

    /* 驱动是快照的主数据源，打开失败时不发布只有部分字段的数据。 */
    m_driverFd = ::open(ATK_MEM_DEVICE_PATH, O_RDONLY | O_CLOEXEC);
    if (m_driverFd < 0) {
        const QString errorMessage = QStringLiteral("无法打开内存监控设备");
        qCritical() << "[SystemMonitor] 打开内存监控驱动失败:"
                    << ATK_MEM_DEVICE_PATH << std::strerror(errno);
        emit errorOccurred(errorMessage);
        return;
    }

    /* 定时结束发送 timeout，执行onTimeout() */
    m_timer = new QTimer(this);
    connect(m_timer, &QTimer::timeout,
            this, &SystemMonitor::onTimeout);
    
    // 手动执行一次onTimeout()
    // 目的是让程序刚启动时就立即采集数据，避免用户等待一秒才能看到监控信息
    onTimeout();

    // 启动周期性定时器
    m_timer->start(intervalMs);
}

/* 停止周期采样并关闭内存监控设备。 */
void SystemMonitor::stopMonitoring() {
    // 关闭定时器
    if (m_timer) {
        m_timer->stop();
    }

    if (m_driverFd >= 0) {
        ::close(m_driverFd);
        m_driverFd = -1;
    }
}

/* 发布一份有效快照，并完成待处理的内存整理前后快照配对。 */
void SystemMonitor::onTimeout() {
    SystemMemorySnapshot snapshot;

    /* 填写结构体数据 */
    if (!collectSnapshot(snapshot)) {
        emit errorOccurred(QStringLiteral("内存采样失败"));
        return;
    }

    /* 将这一次获取的数据通过 Qt 信号发送给 UI 主线程 */
    publishSnapshot(snapshot);

    if (m_waitingForAfterSnapshot) {
        /*
         * 整理前后快照使用相同的周期采样路径，避免即时补采与正常采样
         * 采用不同时间口径；写入成功后的第一份有效快照作为整理后数据。
         */
        m_waitingForAfterSnapshot = false;
        emit compactionFinished(m_beforeCompactionSnapshot, snapshot);
    }
}

/* 从内核驱动与 procfs 采集同一轮监控数据并计算用户态派生指标。 */
bool SystemMonitor::collectSnapshot(SystemMemorySnapshot &snapshot) {
    /* 驱动快照读取失败时整次采样作废，避免不同来源的数据时间错位。 */
    if (!readDriverSnapshot(snapshot.memory)) {
        return false;
    }

    snapshot.sampledAt = QDateTime::currentDateTime();

    /* 相邻两次采样时间窗口内 CPU 非空闲时间占这段总时间的比例 */
    snapshot.cpuRate = readCpuRate();

    if (snapshot.memory.total_ram > 0) {
        /* MemAvailable 包含可回收内存，比 MemFree 更适合表示实际可用容量。 */
        snapshot.memRate = (static_cast<double>(snapshot.memory.total_ram) - static_cast<double>(snapshot.memory.available_ram)) / static_cast<double>(snapshot.memory.total_ram) * 100.0;
        snapshot.memRate = qBound(0.0, snapshot.memRate, 100.0);
    }

    /* 驱动提供 CMA 空闲量，CMA 总量从 /proc/meminfo 补齐后才能计算使用率。 */
    snapshot.cmaTotalValid = readCmaTotal(snapshot.cmaTotalBytes);
    if (snapshot.cmaTotalValid && snapshot.cmaTotalBytes > 0) {
        snapshot.cmaRate = (static_cast<double>(snapshot.cmaTotalBytes) - static_cast<double>(snapshot.memory.cma_free)) / static_cast<double>(snapshot.cmaTotalBytes) * 100.0;
        snapshot.cmaRate = qBound(0.0, snapshot.cmaRate, 100.0);
        snapshot.cmaRateValid = true;
    }

    return true;
}

/* 从字符设备读取并校验一份完整的内核内存快照。 */
bool SystemMonitor::readDriverSnapshot(struct atk_mem_snapshot &snapshot) {
    if (m_driverFd < 0) {
        return false;
    }

    /* 驱动按普通文件语义维护偏移；每次采样都从一份新快照的起点读取。 */
    if (::lseek(m_driverFd, 0, SEEK_SET) < 0) {
        qWarning() << "[SystemMonitor] 重置内存监控设备偏移失败:"
                   << std::strerror(errno);
        return false;
    }

    const ssize_t bytesRead = ::read(m_driverFd, &snapshot, sizeof(snapshot));
    if (bytesRead < 0) {
        qWarning() << "[SystemMonitor] 读取内存快照失败:"
                   << std::strerror(errno);
        return false;
    }
    if (bytesRead != static_cast<ssize_t>(sizeof(snapshot))) {
        qWarning() << "[SystemMonitor] 内存快照长度不一致，期望"
                   << sizeof(snapshot) << "字节，实际" << bytesRead << "字节";
        return false;
    }

    return true;
}

/* 从 /proc/meminfo 读取 CmaTotal，并统一换算为字节。 */
bool SystemMonitor::readCmaTotal(quint64 &cmaTotalBytes) const {
    QFile file(QString::fromLatin1(kMemInfoPath));
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return false;
    }

    /* procfs 文件的大小通常为 0，逐行读取直到 readLine() 返回空数据。 */
    while (true) {
        const QByteArray rawLine = file.readLine();
        if (rawLine.isEmpty()) {
            break;
        }

        const QByteArray line = rawLine.simplified();
        if (!line.startsWith("CmaTotal:")) {
            continue;
        }

        /* simplified() 已将连续空白压缩，可按“名称 数值 单位”解析。 */
        const QList<QByteArray> fields = line.split(' ');
        if (fields.size() != 3 || fields.at(2) != "kB") {
            return false;
        }

        bool ok = false;
        const quint64 totalKb = fields.at(1).toULongLong(&ok);
        if (!ok) {
            return false;
        }

        cmaTotalBytes = totalKb * 1024ULL;
        return true;
    }

    return false;
}

/* 根据 /proc/stat 两次累计计数的差值计算采样区间 CPU 使用率 */
double SystemMonitor::readCpuRate() {
    QFile file(QString::fromLatin1(kCpuStatPath));
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return 0.0;
    }

    /* 只读取第一行 */
    const QStringList fields = QString::fromUtf8(file.readLine())
                                   .simplified()
                                   .split(QLatin1Char(' '));
    if (fields.size() < 8 || fields.at(0) != QStringLiteral("cpu")) {
        return 0.0;
    }

    const quint64 user = fields.at(1).toULongLong();
    const quint64 nice = fields.at(2).toULongLong();
    const quint64 system = fields.at(3).toULongLong();
    const quint64 idle = fields.at(4).toULongLong(); // CPU 空闲时间
    const quint64 iowait = fields.at(5).toULongLong();
    const quint64 irq = fields.at(6).toULongLong();
    const quint64 softirq = fields.at(7).toULongLong();

    /*
     * /proc/stat 保存开机以来的累计时间，使用相邻采样差值计算区间使用率。
     * 当前口径扣除 idle，iowait 计入 CPU 非空闲时间。
     */
    const quint64 total = user + nice + system + idle + iowait + irq + softirq;
    const quint64 totalDelta = total - m_previousCpuTotal; // 相邻两次差值
    const quint64 idleDelta = idle - m_previousCpuIdle;    // 相邻两次差值

    /* 第一次调用以 0 为基线，得到的是开机以来平均值；后续才是 1 Hz 区间值。 */
    m_previousCpuTotal = total;
    m_previousCpuIdle = idle;

    if (totalDelta == 0) {
        return 0.0;
    }

    // 一段时间内 CPU 非空闲时间占这段总时间的比例
    return static_cast<double>(totalDelta - idleDelta) / static_cast<double>(totalDelta) * 100.0;
}

/* 将同一份采样结果拆分为界面各区域使用的更新信号。 */
void SystemMonitor::publishSnapshot(const SystemMemorySnapshot &snapshot) {
    /* 各信号均来自同一份快照，UI 可分别更新卡片和趋势图而不重复采样。 */
    emit memorySnapshotUpdated(snapshot);
    emit cpuRateUpdated(snapshot.cpuRate);
    emit memRateUpdated(snapshot.memRate);
    if (snapshot.cmaRateValid) {
        emit cmaRateUpdated(snapshot.cmaRate);
    }
}

/* 保存整理前快照并触发一次全局物理内存整理。 */
void SystemMonitor::requestGlobalCompaction() {
    /* 采集整理前的内存快照 */
    SystemMemorySnapshot beforeSnapshot;
    if (!collectSnapshot(beforeSnapshot)) {
        emit compactionFailed(QStringLiteral("无法获取整理前内存快照"));
        return;
    }

    /* 写 sysctl 可能同步执行较重的整理工作，因此始终在监控线程中完成。 */
    const int compactFd = ::open(kCompactMemoryPath, O_WRONLY | O_CLOEXEC);
    if (compactFd < 0) {
        const int openErrno = errno;
        emit compactionFailed(QStringLiteral("打开 %1 失败：%2")
                                  .arg(QString::fromLatin1(kCompactMemoryPath),
                                       QString::fromLocal8Bit(std::strerror(openErrno))));
        return;
    }

    const ssize_t bytesWritten = ::write(compactFd,
                                         kCompactCommand,
                                         sizeof(kCompactCommand) - 1);
    const int writeErrno = errno;
    ::close(compactFd);

    /* compact_memory 命令完整写入后才记录本次提交。 */
    if (bytesWritten < 0) {
        emit compactionFailed(QStringLiteral("写入 %1 失败：%2")
                                  .arg(QString::fromLatin1(kCompactMemoryPath),
                                       QString::fromLocal8Bit(std::strerror(writeErrno))));
        return;
    }
    if (bytesWritten != static_cast<ssize_t>(sizeof(kCompactCommand) - 1)) {
        emit compactionFailed(QStringLiteral("写入 %1 不完整：期望 2 字节，实际 %2 字节")
                                  .arg(QString::fromLatin1(kCompactMemoryPath))
                                  .arg(static_cast<qlonglong>(bytesWritten)));
        return;
    }

    /* 保存整理前的快照 */
    m_beforeCompactionSnapshot = beforeSnapshot;

    /* 标记需要等待整理后的采样 */
    m_waitingForAfterSnapshot = true;

    /* 通知 UI 整理命令已经成功写入 */
    emit compactionSubmitted(beforeSnapshot);
}