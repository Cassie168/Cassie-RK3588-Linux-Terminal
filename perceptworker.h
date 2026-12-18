#ifndef PERCEPTWORKER_H
#define PERCEPTWORKER_H

#include <atomic>
#include <mutex>

#include <QObject>
#include <QString>

/**
 * @class PerceptWorker
 * @brief 感知事件处理 Worker - 负责读取外部触发信号
 *
 * @details
 * PerceptWorker 运行于独立线程，通过 poll 同时等待：
 * - 触发驱动事件
 * - 应用退出 eventfd
 *
 */
class PerceptWorker : public QObject {
    Q_OBJECT
  public:
    explicit PerceptWorker(QObject *parent = nullptr);
    ~PerceptWorker() override;

  signals:
    /* 通知 UI 设备在线 */
    void ready();

    /* 	通知主线程请求抓拍 */
    void perceptTriggered();

    /* 	通知 UI 显示错误 */
    void errorOccurred(QString msg);

  public slots:
    /* 启动 GPIO 监听循环 */
    void startWork();

    /* 请求停止监听，并唤醒工作线程 */
    void stopWork();

  private:
    /* 原子变量，记录是否收到停止请求 */
    std::atomic<bool> m_stopRequested;

    /* 	互斥锁，协调线程启动和停止 */
    std::mutex m_stateMutex;

    /* 标记 startWork() 是否正在运行 */
    bool m_workerActive;

    int m_fd;     /* /dev/percept_ctrl，只由工作线程打开和关闭 */
    int m_stopFd; /* eventfd 文件描述符，用于唤醒线程，执行停止 */
};

#endif // PERCEPTWORKER_H