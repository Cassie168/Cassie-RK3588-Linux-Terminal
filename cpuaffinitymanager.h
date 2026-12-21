#ifndef CPUAFFINITYMANAGER_H
#define CPUAFFINITYMANAGER_H

#include <QList>
#include <QString>

/*
 * 通过 CPU_AFFINITY_ENABLED 控制是否启用亲和性机制。
 * 开启亲和性：#define CPU_AFFINITY_ENABLED 1
 * 关闭亲和性：#define CPU_AFFINITY_ENABLED 0
 */

#ifndef CPU_AFFINITY_ENABLED
#define CPU_AFFINITY_ENABLED 1
#endif

/**
 * @class CpuAffinityManager
 * @brief 设置当前线程的 CPU 亲和性和名称
 *
 * @details
 * 该类提供三个核心接口用于异构多核系统的性能优化：
 * 1. bindToCore() - 将线程锚定到单一物理核心
 * 2. bindToCores() - 将线程限制在核心集群范围内
 * 3. setThreadName() - 为线程设置可读名称便于调试
 *
 * @note 核心绑定策略说明：
 * - RK3588 大核 (CPU 4-7): 适合视频处理等计算密集型任务
 * - RK3588 小核 (CPU 0-3): 适合感知等 IO 密集型任务
 */
class CpuAffinityManager {
  public:
    /* ==========================================
     * 接口 1：单核亲和性
     * ========================================== */
    /**
     * @brief 将当前线程限制在一个 CPU 核心运行
     * @param coreId 目标核心 ID (0-7)
     */
    static void bindToCore(int coreId);

    /* ==========================================
     * 接口 2：多核亲和性
     * ========================================== */
    /**
     * @brief 将当前线程限制在核心集群范围内调度 (用于负载均衡)
     * @param coreIds 目标核心列表 (如 {0,1,2,3} 为小核组)
     */
    static void bindToCores(const QList<int> &coreIds);

    /* ==========================================
     * 接口 3：线程命名
     * ========================================== */
    /**
     * @brief 设置当前线程名称 (用于 top/htop 监控)
     * @param name 线程名 (最长 15 字符)
     */
    static void setThreadName(const QString &name);

  private:
    CpuAffinityManager() = delete;  // =delete 表示显式禁用这个构造函数
};

#endif // CPUAFFINITYMANAGER_H