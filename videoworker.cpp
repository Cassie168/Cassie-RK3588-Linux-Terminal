#include "videoworker.h"
#include "cpuaffinitymanager.h"
#include "rgaworker.h"
#include "videodevice.h"

#include <QDebug>
#include <QMutexLocker>

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/poll.h>
#include <unistd.h>

#include <xf86drm.h>
#include <xf86drmMode.h>

/*
 * 视频线程串行持有 V4L2、RGA 和 DRM 资源。跨线程入口通过原子变量
 * 和抓拍请求锁传递状态，其他线程不访问硬件对象。
 */
namespace {

constexpr char kVideoDevicePath[] = "/dev/video22";
constexpr char kDrmDevicePath[] = "/dev/dri/card0";
/* 摄像头为横向 16:9，RGA 顺时针旋转 270° 后输出竖向 9:16。 */
constexpr int kDisplayWidth = 1080;
constexpr int kDisplayHeight = 1920;
constexpr int kFramePoolSize = 4;
constexpr int kVideoPollTimeoutMs = 1000;

} // namespace

/* 初始化线程间共享的运行、显示背压和抓拍请求状态。 */
VideoWorker::VideoWorker(QObject *parent)
    : QObject(parent), m_isVideoRunning(false), m_stopRequested(false), m_isUiBusy(false), m_displayEnabled(true), m_drmFd(-1) {
}

/* 停止采集，并在 UI 不再引用映射后释放 DRM 资源。 */
VideoWorker::~VideoWorker() {
    stopWork();
    destroyDumbPool();
    if (m_drmFd >= 0)
        close(m_drmFd);
}

/* UI 绘制完当前帧后释放背压，允许视频线程发布下一帧。 */
void VideoWorker::releaseBackpressure() {
    m_isUiBusy.store(false, std::memory_order_release);
}

/* 建立显示关闭栅栏，阻止采集线程继续发布 DRM 映射视图。 */
void VideoWorker::disableDisplay() {
    /* release 写入与采集线程的 acquire 读取配对。 */
    m_displayEnabled.store(false, std::memory_order_release);
    m_isUiBusy.store(false, std::memory_order_release);
}

/* 提交抓拍请求，只更新请求状态。 */
VideoWorker::SnapshotRequestResult
VideoWorker::requestSnapshot(const QString &outputPath) {
    /* 请求状态可能由 UI 线程提交，由视频线程消费，必须整体加锁。 */
    QMutexLocker locker(&m_snapshotMutex);
    if (!m_isVideoRunning.load(std::memory_order_acquire))
        return SnapshotRequestResult::VideoUnavailable;

    /* m_snapshotPending 将抓拍请求串行化。 */
    if (m_snapshotPending)
        return SnapshotRequestResult::Busy;

    m_snapshotPending = true;
    m_snapshotOutputPath = outputPath;
    return SnapshotRequestResult::Accepted;
}

/* 请求采集循环退出，并关闭新的抓拍请求入口。 */
void VideoWorker::stopWork() {
    /* poll() 最长阻塞 1 秒，超时后会检查该停止标志。 */
    m_stopRequested.store(true, std::memory_order_release);
    m_isVideoRunning.store(false, std::memory_order_release);
}

/* 结束当前抓拍请求并上报失败。 */
void VideoWorker::failPendingSnapshot(const QString &reason) {
    QString outputPath;

    {
        QMutexLocker locker(&m_snapshotMutex);
        if (!m_snapshotPending)
            return;

        outputPath = m_snapshotOutputPath;
        clearSnapshotRequestLocked();
    }

    /* 在锁外发送失败信号，避免信号接收方间接重入抓拍接口造成死锁。 */
    emit snapshotFailed(reason, outputPath);
}

/* 清除抓拍请求，调用方必须持有 m_snapshotMutex。 */
void VideoWorker::clearSnapshotRequestLocked() {
    m_snapshotPending = false;
    m_snapshotOutputPath.clear();
}

/* 打开用于分配 dumb buffer 的 DRM 设备。 */
bool VideoWorker::initDrm() {
    /* dumb buffer 的创建、映射和销毁都通过同一个 DRM 主节点完成。 */
    m_drmFd = open(kDrmDevicePath, O_RDWR | O_CLOEXEC);
    if (m_drmFd < 0) {
        qCritical() << "[DRM] Failed to open" << kDrmDevicePath << ":"
                    << strerror(errno);
        return false;
    }
    qDebug() << "[DRM] Device opened successfully. FD:" << m_drmFd;
    return true;
}

/* 创建4块缓冲区的管理结构 */
bool VideoWorker::allocateDumbPool() {
    if (m_drmFd < 0)
        return false;

    /* 预先分配固定池，采集循环中不再创建或销毁显示内存。 */
    m_framePool.clear();
    m_framePool.resize(kFramePoolSize); // 4

    // 申请真正的 DRM 图像内存，4块缓冲区
    for (int i = 0; i < kFramePoolSize; ++i) {
        struct drm_mode_create_dumb args;
        memset(&args, 0, sizeof(args)); // 清零结构体

        /* 显存尺寸与旋转后的竖屏 RGA 输出一致。 */
        args.width = kDisplayWidth;
        args.height = kDisplayHeight;
        args.bpp = 32; /* ARGB8888 格式 */

        // 向 DRM 驱动申请内存
        if (ioctl(m_drmFd, DRM_IOCTL_MODE_CREATE_DUMB, &args) < 0) {
            qCritical() << "[DRM] Failed to create dumb buffer at index" << i;
            destroyDumbPool();
            return false;
        }

        /* pitch 由 DRM 返回，可能大于 width*4，RGA 和 QImage 都必须沿用。 */
        m_framePool[i].handle = args.handle;
        m_framePool[i].size = args.size;
        m_framePool[i].width = args.width;
        m_framePool[i].height = args.height;
        m_framePool[i].pitch = args.pitch;
        m_framePool[i].virWidth = args.pitch / 4; // 因为 BGRA8888 每个像素4字节，所以要将字节步幅转换成像素步幅

        // 获取映射偏移量 map_args.offset
        // 告诉 mmap() 映射哪块缓冲区
        struct drm_mode_map_dumb map_args;
        memset(&map_args, 0, sizeof(map_args));
        map_args.handle = args.handle;
        if (ioctl(m_drmFd, DRM_IOCTL_MODE_MAP_DUMB, &map_args) < 0) {
            qCritical() << "[DRM] Failed to get mmap offset at index" << i;
            destroyDumbPool();
            return false;
        }

        void *mapAddr = mmap(nullptr, args.size, PROT_READ | PROT_WRITE,
                             MAP_SHARED, m_drmFd, map_args.offset);
        if (mapAddr == MAP_FAILED) {
            qCritical() << "[DRM] Failed to mmap dumb buffer at index" << i
                        << "Error:" << strerror(errno);
            m_framePool[i].mapAddr = nullptr;
            destroyDumbPool();
            return false;
        }
        m_framePool[i].mapAddr = mapAddr; // 现在程序就可以使用这个虚拟地址访问对应的 DRM 图像内存

        qDebug() << "[DRM] Alloc Frame" << i
                 << "| Pitch:" << args.pitch
                 << "| VirW:" << m_framePool[i].virWidth;
    }
    return true;
}

/* 销毁显存池：释放所有 DRM 资源 */
void VideoWorker::destroyDumbPool() {
    if (m_drmFd < 0)
        return;

    /* 先解除用户态映射，再销毁对应的内核 GEM 对象。 */
    for (auto &frame : m_framePool) {
        /* 解除内存映射 */
        if (frame.mapAddr && frame.mapAddr != MAP_FAILED) {
            munmap(frame.mapAddr, frame.size);
            frame.mapAddr = nullptr;
        }
        /* 销毁 DRM Buffer */
        if (frame.handle != 0) {
            struct drm_mode_destroy_dumb args;
            memset(&args, 0, sizeof(args));
            args.handle = frame.handle;
            ioctl(m_drmFd, DRM_IOCTL_MODE_DESTROY_DUMB, &args);
            frame.handle = 0;
        }
    }
    m_framePool.clear();
    qDebug() << "[DRM] Memory pool destroyed.";
}

/* ===============================
 * 视频采集主工作流
 * =============================== */

/* 线程入口函数：初始化硬件并启动采集循环 */
void VideoWorker::startWork() {
    /* 检查线程是否已经被要求退出 */
    if (m_stopRequested.load(std::memory_order_acquire)) // 读取原子变量的值
        return;

    /* 0. 配置视频线程的 CPU 亲和性和名称。 */
    CpuAffinityManager::bindToCore(6);
    CpuAffinityManager::setThreadName("Thread_Video");

    /* 1. 初始化摄像头 */
    m_video = std::make_unique<VideoDevice>(kVideoDevicePath);
    /* V4L2 设备依次完成打开、格式协商和 STREAMON。 */
    if (!m_video->openDevice() || !m_video->initDevice() || !m_video->startCapturing()) {
        emit errorOccurred("Failed to start Camera!");
        m_video.reset();
        destroyDumbPool();
        close(m_drmFd);
        m_drmFd = -1;
        return;
    }

    /* 2. 初始化 DRM 缓冲池 */
    if (!initDrm() || !allocateDumbPool()) {
        emit errorOccurred("Failed to init DRM Memory Pool!");
        if (m_drmFd >= 0) {
            close(m_drmFd);
            m_drmFd = -1;
        }
        return;
    }

    /* 3. 创建 RGA 对象 */
    m_rga = std::make_unique<RgaWorker>();

    if (m_stopRequested.load(std::memory_order_acquire)) {
        /* 初始化期间到达的停止请求在进入采集循环前完成硬件收尾*/
        m_video->stopCapturing();
        m_video->closeDevice();
        qDebug() << "[Video] Start cancelled by an earlier stop request.";
        return;
    }

    /* 4. 硬件资源就绪后开放抓拍请求并进入采集循环。 */
    m_isVideoRunning.store(true, std::memory_order_release); // 标记视频模块已经启动
    int dmaBufFd = -1;                                       // 当前出队帧导出的 DMA-BUF FD
    struct pollfd fds[1];                                    // 单独等待摄像头帧就绪
    fds[0].fd = m_video->getFd();                            // V4L2 非阻塞设备描述符
    fds[0].events = POLLIN;                                  // 驱动已有完成帧可供 DQBUF

    int frameIndex = 0;

    qDebug() << "[Video] Pipeline Started. Waiting for frames...";

    while (!m_stopRequested.load(std::memory_order_acquire) && m_isVideoRunning.load(std::memory_order_acquire)) {
        /* 有限超时既避免空转，也为没有新帧时的停止请求提供检查机会。 */
        fds[0].revents = 0;
        int ret = poll(fds, 1, kVideoPollTimeoutMs);

        if (ret > 0) { // 有事件发生
            if (fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                qCritical() << "[Video] V4L2 poll reported an error. revents="
                            << Qt::hex << fds[0].revents << Qt::dec;
                /* poll() 发生错误。 */
                failPendingSnapshot(QStringLiteral("video_poll_error"));
                break;
            }

            if (!(fds[0].revents & POLLIN))
                continue;

            if (m_video->getFrame(&dmaBufFd)) { // 从 V4L2 队列取出采集好的 buffer
                /* 1. 读取抓拍请求；复制路径后释放锁，RGA 和 QImage 操作不占用请求锁。 */
                QString snapshotPath;
                bool snapshotCandidate = false;
                {
                    QMutexLocker locker(&m_snapshotMutex);
                    if (m_snapshotPending) {
                        snapshotPath = m_snapshotOutputPath;
                        snapshotCandidate = true;
                    }
                } // 离开大括号自动 unlock

                /*
                 * 2. 尝试取得显示发布权。
                 * 判断 UI 是否空闲——单帧背压机制
                 */
                bool publishDisplay = false;
                if (m_displayEnabled.load(std::memory_order_acquire)) {
                    bool expected = false;

                    // 原子操作：检查 m_isUiBusy 当前是否等于 expected。如果相等，就将其修改为 true 并返回成功
                    publishDisplay = m_isUiBusy.compare_exchange_strong(
                        expected, true,
                        std::memory_order_acq_rel,
                        std::memory_order_acquire);

                    /* 显示关闭时立即归还发布权。 */
                    if (publishDisplay && !m_displayEnabled.load(std::memory_order_acquire)) {
                        m_isUiBusy.store(false, std::memory_order_release);
                        publishDisplay = false;
                    }
                }

                /*
                 * 3. 取得显示发布权后，在四块缓冲区之间轮转。
                 * UI 繁忙时跳过当前帧转换，待处理的抓拍请求保留到。
                 * 下一张能够发布的显示帧。
                 */
                if (publishDisplay) {
                    const int targetPoolIdx = frameIndex % kFramePoolSize; // 选择一块 DRM 缓冲区
                    bool conversionOk = false;

                    /* 4. 转换当前视频帧，显示和抓拍复用同一份转换结果。 */
                    VideoFrame &targetFrame = m_framePool[targetPoolIdx];
                    if (targetFrame.mapAddr) {
                        // 执行 RGA 转换
                        conversionOk = m_rga->convert(
                                           dmaBufFd,            // 输入图像的 DMA-BUF FD
                                           targetFrame.mapAddr, // 输出图像的 DRM 映射地址
                                           m_video->getWidth(), m_video->getHeight(),
                                           m_video->getWidthStride(),
                                           kDisplayWidth, kDisplayHeight,
                                           targetFrame.virWidth) == 0;
                    }

                    // **** 到这里，一帧摄像头图像就已经转换成 Qt 可以显示的图像了

                    if (!conversionOk) {
                        /* 转换失败时释放显示背压。 */
                        m_isUiBusy.store(false, std::memory_order_release);
                        if (snapshotCandidate)
                            failPendingSnapshot(
                                QStringLiteral("rga_conversion_failed"));
                    } else {
                        if (snapshotCandidate) {
                            /*
                             * 5. 深拷贝抓拍图像。
                             * QImage 视图本身不拥有 DRM 内存，必须在缓冲区复用前 copy()；
                             * 深拷贝结果才能安全通过队列连接交给图片保存线程。
                             */

                            // 引用 DRM 缓冲区中已有的图像数据
                            const QImage frameView(
                                static_cast<uchar *>(targetFrame.mapAddr), // DRM 缓冲区映射地址
                                targetFrame.width,
                                targetFrame.height,
                                targetFrame.pitch,
                                QImage::Format_RGB32);

                            // copy() 深拷贝，另外申请一块独立内存，将图像数据完整复制过去
                            QImage ownedImage = frameView.copy();
                            if (ownedImage.isNull()) {
                                failPendingSnapshot(
                                    QStringLiteral("image_copy_failed"));
                            } else {
                                /* 6. 清除当前请求并把独立图像交给保存线程 */
                                {
                                    QMutexLocker locker(&m_snapshotMutex);
                                    clearSnapshotRequestLocked();
                                }
                                emit snapshotFrameReady(ownedImage, snapshotPath); // Qt 的信号与槽机制 异步处理
                            }
                        }

                        /* 7. 发布显示帧；frameReady 携带索引，像素内存仍归 VideoWorker */
                        if (m_displayEnabled.load(std::memory_order_acquire)) {
                            emit frameReady(targetPoolIdx);
                            frameIndex++;
                        } else {
                            m_isUiBusy.store(false, std::memory_order_release);
                        }
                    }
                }

                /*
                 * QBUF 失败后，当前已出队的缓冲区无法返回采集队列，
                 * 因此停止当前采集循环，避免可用缓冲区继续减少。
                 */
                if (!m_video->releaseFrame()) { // 归还 V4L2 采集缓冲区，将采集缓冲区重新交还给摄像头驱动
                    qCritical() << "[Video] VIDIOC_QBUF failed:"
                                << strerror(errno);
                    /* V4L2 缓冲区重新入队失败。 */
                    failPendingSnapshot(QStringLiteral("video_qbuf_error"));
                    m_isVideoRunning.store(false, std::memory_order_release);
                    break;
                }
            } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
                qWarning() << "[Video] VIDIOC_DQBUF failed:"
                           << strerror(errno);
            }
        } else if (ret == 0) {
            qWarning() << "[Video] V4L2 poll timeout.";
        } else {
            if (errno == EINTR)
                continue;

            qCritical() << "[Video] Poll error:" << strerror(errno);
            /* poll() 发生错误。 */
            failPendingSnapshot(QStringLiteral("video_poll_error"));
            break;
        }
    }

    /* 视频采集循环结束。 */
    m_isVideoRunning.store(false, std::memory_order_release);

    failPendingSnapshot(QStringLiteral("video_stopped"));

    /* DRM 池保留到析构阶段，避免 UI 持有的外部 QImage 悬空 */
    m_video->stopCapturing();
    m_video->closeDevice();

    qDebug() << "[Video] Worker stopped.";
}