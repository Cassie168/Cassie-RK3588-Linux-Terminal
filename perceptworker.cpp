#include "perceptworker.h"
#include "cpuaffinitymanager.h"

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <QDebug>

#include "driver/percept_drv/percept_uapi.h"

/*
 * PerceptWorker 独占触发字符设备，并用 eventfd 把其他线程的停止请求
 * 转换为 poll() 事件。停止请求到达时可以直接唤醒工作线程。
 */
namespace {

/* 将 errno 和对应系统错误文本组合为可直接上报的消息。 */
QString makeErrnoMessage(const QString &operation, int errorNumber) {
    return QStringLiteral("%1: %2 (errno=%3)")
        .arg(operation, QString::fromLocal8Bit(std::strerror(errorNumber)))
        .arg(errorNumber);
}

/* 读空 eventfd 计数，消耗已经到达的停止唤醒。 */
void drainEventFd(int fd) {
    if (fd < 0)
        return;

    std::uint64_t value = 0;
    while (::read(fd, &value, sizeof(value)) == static_cast<ssize_t>(sizeof(value))) {
        /* eventfd 是计数器，一次读取通常已经清空；循环处理并发写入。 */
    }
}

} // namespace

/* 创建用于跨线程唤醒 poll() 的非阻塞 eventfd。 */
PerceptWorker::PerceptWorker(QObject *parent)
    : QObject(parent), m_stopRequested(false), m_workerActive(false), m_fd(-1), m_stopFd(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)) // 创建m_stopFd，计数器初始值为 0
{
    if (m_stopFd < 0) {
        qCritical() << "[Percept] Failed to create stop eventfd:"
                    << std::strerror(errno);
    }
}

/* 请求工作循环停止，并回收触发设备和 eventfd。 */
PerceptWorker::~PerceptWorker() {
    /* stopWork() 可重复调用，析构阶段可以安全补发停止请求。 */
    stopWork();

    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        /* 正常生命周期应由所属 QThread 先退出，再销毁 Worker。 */
        if (m_workerActive) {
            qCritical() << "[Percept] Destroyed while worker is still active.";
        }
    }

    if (m_fd >= 0) {
        ::close(m_fd);
        m_fd = -1;
    }
    if (m_stopFd >= 0) {
        ::close(m_stopFd);
        m_stopFd = -1;
    }
}

/* 停止工作：设置标志并通过 eventfd 立即唤醒 poll()。 */
void PerceptWorker::stopWork() {
    bool shouldWake = false;
    {
        /*
         * 在同一把锁下设置停止标志并观察活动状态，避免 startWork()
         * 刚进入 poll() 时遗漏本次 eventfd 唤醒。
         */
        std::lock_guard<std::mutex> lock(m_stateMutex);
        m_stopRequested.store(true, std::memory_order_release); // 设置停止标志
        shouldWake = m_workerActive;
    }

    if (!shouldWake || m_stopFd < 0)
        return;

    /* 向 eventfd 写入一个 64 位整数 1 */
    const std::uint64_t wakeValue = 1;
    ssize_t written;
    do {
        written = ::write(m_stopFd, &wakeValue, sizeof(wakeValue));
    } while (written < 0 && errno == EINTR);

    /* EAGAIN 表示 eventfd 已有待处理的停止计数，本次唤醒已经生效。 */
    if (written < 0 && errno != EAGAIN) {
        qWarning() << "[Percept] Failed to signal stop eventfd:"
                   << std::strerror(errno);
    }
}

/* 在线程入口中打开触发设备，并阻塞等待硬件事件或停止通知。 */
void PerceptWorker::startWork() {
    {
        /* C++ 的 RAII 锁管理方式。
         * 进入作用域时自动加锁，离开作用域时自动解锁，即使中途执行 return 也能正常释放锁
         */
        std::lock_guard<std::mutex> lock(m_stateMutex);

        /* Worker 设计为一次性运行，重复启动会争用同一设备和成员描述符。 */
        if (m_workerActive) {
            qWarning() << "[Percept] Ignoring duplicate startWork() call.";
            return;
        }

        /*
         * PerceptWorker 跟随所属 QThread 的一次性生命周期。如果线程启动前
         * 已经收到停止请求，此处不能重置停止标志，否则窗口退出过程中
         * 仍可能启动新的设备等待循环。
         */
        if (m_stopRequested.load(std::memory_order_acquire)) {
            qDebug() << "[Percept] Start skipped because stop was already requested.";
            return;
        }

        m_workerActive = true;
    }

    /* 定义清理函数 */
    auto finishWork = [this]() {
        if (m_fd >= 0) {
            ::close(m_fd); // 关闭 GPIO 字符设备
            m_fd = -1;
        }

        std::lock_guard<std::mutex> lock(m_stateMutex);
        m_workerActive = false; // 恢复工作状态
    };

    if (m_stopFd < 0) {
        emit errorOccurred(QStringLiteral("Failed to create PerceptWorker stop eventfd"));
        finishWork();
        return;
    }

    /* 1. 非阻塞打开设备，休眠等待由 poll() 完成 */
    m_fd = ::open(PERCEPT_DEVICE_PATH, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (m_fd < 0) {
        const int openError = errno;
        emit errorOccurred(makeErrnoMessage(
            QStringLiteral("Failed to open %1")
                .arg(QString::fromLatin1(PERCEPT_DEVICE_PATH)),
            openError));
        finishWork();
        return;
    }

    /* 将低频触发处理限制在 RK3588 小核 CPU 0～3。 */
    CpuAffinityManager::bindToCores({ 0, 1, 2, 3 });
    CpuAffinityManager::setThreadName("Thread_Percept");

    struct pollfd pollFds[2];
    /* 索引 0 对应硬件事件，索引 1 对应跨线程停止事件。 */
    pollFds[0].fd = m_fd;
    pollFds[0].events = POLLIN;
    pollFds[0].revents = 0;
    pollFds[1].fd = m_stopFd;
    pollFds[1].events = POLLIN;
    pollFds[1].revents = 0;

    emit ready();

    bool fatalError = false;

    /* 2. 阻塞等待硬件事件或 eventfd 停止通知。 */
    while (!m_stopRequested.load(std::memory_order_acquire) && !fatalError) { // 只要没有收到停止请求，并且没有发生致命错误，就一直等待事件
        pollFds[0].revents = 0;
        pollFds[1].revents = 0;

        const int pollResult = ::poll(pollFds, 2, -1);
        if (pollResult < 0) {
            const int pollError = errno;
            if (pollError == EINTR)
                continue;

            const QString message = makeErrnoMessage(
                QStringLiteral("Percept poll failed"), pollError);
            emit errorOccurred(message);
            break;
        }

        if (pollFds[1].revents & POLLIN) {
            /* 停止通知优先于本轮可能同时到达的感知事件。 */
            drainEventFd(m_stopFd); // 通过 read() 读取并清空 eventfd 中的计数
            break;
        }
        if (pollFds[1].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            const QString message = QStringLiteral("Percept stop eventfd became invalid");
            emit errorOccurred(message);
            break;
        }

        if (pollFds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            const QString message = QStringLiteral(
                "Trigger device reported POLLERR/POLLHUP/POLLNVAL");
            emit errorOccurred(message);
            break;
        }

        if (pollFds[0].revents & POLLIN) {
            std::uint8_t eventValue = 0;
            ssize_t bytesRead;

            do {
                bytesRead = ::read(m_fd, &eventValue, PERCEPT_EVENT_SIZE);
            } while (bytesRead < 0 && errno == EINTR && !m_stopRequested.load(std::memory_order_acquire));

            if (bytesRead == static_cast<ssize_t>(PERCEPT_EVENT_SIZE)) {
                /* 长度正确后仍校验协议标记，防止错误数据触发抓拍。 */
                if (eventValue != static_cast<std::uint8_t>(PERCEPT_EVENT_VALUE)) {
                    const QString message = QStringLiteral(
                                                "Invalid trigger event marker: %1")
                                                .arg(static_cast<unsigned int>(eventValue));

                    /* 通过 Qt 信号通知 UI 主线程处理抓拍请求，
                    PerceptWorker 只负责感知事件，具体抓拍工作交给后续的视频模块完成。
                     */
                    emit errorOccurred(message);

                    continue;
                }

                qDebug() << "[Percept] Trigger event received.";

                emit perceptTriggered(); // 触发
                
                continue;
            }

            /* poll() 就绪到实际 read() 之间状态可能变化，EAGAIN 可直接重试等待。 */
            if (bytesRead < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
                continue;
            if (bytesRead < 0 && errno == EINTR)
                continue;

            if (bytesRead == 0) {
                const QString message = QStringLiteral(
                    "Trigger device returned unexpected EOF");
                emit errorOccurred(message);
            } else if (bytesRead > 0) {
                const QString message = QStringLiteral(
                                            "Trigger device returned short event: expected %1 byte, got %2")
                                            .arg(PERCEPT_EVENT_SIZE)
                                            .arg(bytesRead);
                emit errorOccurred(message);
            } else {
                const int readError = errno;
                const QString message = makeErrnoMessage(
                    QStringLiteral("Trigger device read failed"), readError);
                emit errorOccurred(message);
            }

            /* EOF、短读和其他读取错误都会破坏固定长度事件协议。 */
            fatalError = true;
        }
    }

    finishWork();
    qDebug() << "[Percept] Worker stopped.";
}
