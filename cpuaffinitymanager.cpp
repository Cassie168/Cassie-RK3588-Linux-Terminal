#include "cpuaffinitymanager.h"

#include <QDebug>

#include <cstring>
#include <pthread.h>
#include <sched.h>

/*
 * 所有接口作用于调用线程，进程内其他 QThread 保持原调度范围。
 * CPU_AFFINITY_ENABLED=0 时保留调用点但不向内核提交亲和性设置。
 */
/* 将当前线程限制在一个 CPU 核心。 */
void CpuAffinityManager::bindToCore(int coreId) {
#if !CPU_AFFINITY_ENABLED
    Q_UNUSED(coreId);   // Qt 提供的宏，用于消除参数未使用产生的编译警告
    return;
#else

    cpu_set_t cpuset;   // CPU 掩码（CPU Mask），用来描述一个线程允许运行在哪些 CPU 上

    CPU_ZERO(&cpuset);
    CPU_SET(coreId, &cpuset);

    const pthread_t currentThread = pthread_self();     // 获取当前正在执行这段代码的线程标识
    const int ret = pthread_setaffinity_np(currentThread,
                                           sizeof(cpu_set_t), &cpuset);

    /* pthread 接口直接返回错误码，不通过 errno 报错。 */
    if (ret != 0) {
        qWarning() << "[System] Failed to bind thread to CPU" << coreId
                   << "Error:" << strerror(ret);
    }
#endif
}

/* 将当前线程限制在指定的 CPU 集合。 */
void CpuAffinityManager::bindToCores(const QList<int> &coreIds) {
#if !CPU_AFFINITY_ENABLED
    Q_UNUSED(coreIds);
    return;
#else
    /* 空集合无法形成有效调度掩码，保持当前线程原有亲和性。 */
    if (coreIds.isEmpty())
        return;

    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);

    QString clusterStr;

    /* 同一掩码中的核心由 Linux 调度器根据负载选择，不固定到某一个核。 */
    for (int id : coreIds) {
        CPU_SET(id, &cpuset);
        clusterStr += QString::number(id) + " ";
    }

    const pthread_t currentThread = pthread_self();
    const int ret = pthread_setaffinity_np(currentThread,
                                           sizeof(cpu_set_t), &cpuset);

    /* 日志同时记录目标核心集合，便于在板端与 taskset/htop 结果核对。 */
    if (ret != 0) {
        qWarning() << "[System] Failed to bind thread to Cluster Cores:"
                   << clusterStr.trimmed() << "Error:" << strerror(ret);
    } else {
        qDebug() << "[System] Thread" << static_cast<qulonglong>(currentThread)
                 << "bound to Cluster:" << clusterStr.trimmed();
    }
#endif
}

/* 设置便于板端观测的线程名称 */
void CpuAffinityManager::setThreadName(const QString &name) {
    /* Linux TASK_COMM_LEN 包含结尾空字符，因此最多保留 15 个可见字符。 */
    const QString truncatedName = name.left(15);
    const pthread_t currentThread = pthread_self();
    const int ret = pthread_setname_np(currentThread,
                                       truncatedName.toUtf8().constData());

    if (ret != 0) {
        qWarning() << "[System] Failed to set thread name:" << truncatedName;
    }
}