#ifndef VIDEOWORKER_H
#define VIDEOWORKER_H

#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

#include <QImage>
#include <QMutex>
#include <QObject>
#include <QString>

class RgaWorker;
class VideoDevice;

/**
 * @struct VideoFrame
 * @brief 用于描述一块 DRM 显示缓冲区
 * 
 * handle 用于销毁 DRM 缓冲区，mapAddr 是 RGA 写入和 QImage 显示时使用的映射地址。
 * 像素内存始终由 VideoWorker 创建和销毁。
 */
struct VideoFrame {
    std::uint32_t handle = 0; /* DRM GEM 句柄 */
    std::uint64_t size = 0;   /* mmap 区域大小 */

    int width = 0;
    int height = 0;
    int pitch = 0;    /* 每行字节数 */
    int virWidth = 0; /* RGA 使用的像素步幅，virWidth = pitch/4 */

    // VideoFrame 本身只保存管理信息，真正的图像数据位于 mapAddr 指向的内存中
    void *mapAddr = nullptr;    // 映射到用户空间的虚拟地址
};

/**
 * @class VideoWorker
 * @brief 负责管理整条视频处理链路，在独立线程中完成 V4L2 采集、RGA 转换和 DRM 缓冲区管理，
 *        通过 frameReady() 将显示缓冲区索引发送给 UI 线程。
 *
 * VideoWorker 在视频线程中独占 V4L2、RGA 和 DRM 资源。UI 只接收
 * DRM 缓冲区索引；抓拍图像在缓冲区复用前深拷贝为独立 QImage，然后交给 SnapshotWorker 保存。
 */
class VideoWorker : public QObject {
    Q_OBJECT
  public:
    enum class SnapshotRequestResult {
        Accepted,        /* 请求已接受，等待可用的视频帧。 */
        Busy,            /* 已有一个抓拍请求正在等待或处理。 */
        VideoUnavailable /* 视频采集尚未启动或已停止。 */
    };

    explicit VideoWorker(QObject *parent = nullptr);
    ~VideoWorker() override;

    /* UI 完成当前帧绘制后释放显示背压。 */
    void releaseBackpressure();

    /*
     * 线程安全。调用后采集线程不再发布引用 DRM 缓冲区的新显示帧。
     */
    void disableDisplay();

    /* 线程安全；提交保存路径，视频资源仍由采集线程操作。 */
    SnapshotRequestResult requestSnapshot(const QString &outputPath);

    /*
     * 返回指定 DRM 缓冲区的只读元数据。
     * UI 在收到 frameReady 后读取，并在关闭显示前停止访问。
     */
    const VideoFrame *getVideoFrame(int index) const {
        if (index < 0 || index >= static_cast<int>(m_framePool.size()))
            return nullptr;
        return &m_framePool[index];
    }

  signals:
    void frameReady(int bufferIndex);
    void errorOccurred(QString msg);

    /* image 已深拷贝，可以跨线程保存。 */
    void snapshotFrameReady(QImage image, QString outputPath);

    /* 上报抓拍失败原因和保存路径。 */
    void snapshotFailed(QString reason, QString outputPath);

  public slots:
    /* 初始化视频链路并运行采集循环。 */
    void startWork();
    /* 请求采集循环退出。 */
    void stopWork();

  private:
    std::unique_ptr<VideoDevice> m_video;   // 管理 VideoDevice 对象
    std::unique_ptr<RgaWorker> m_rga;       // 管理 RgaWorker 对象

    /* 视频可接受抓拍请求，以及外部是否请求停止。 */
    std::atomic<bool> m_isVideoRunning;     // 视频是否正在运行
    std::atomic<bool> m_stopRequested;      // 是否请求停止视频线程

    /* 显示背压状态和显示发布开关。 */
    std::atomic<bool> m_isUiBusy;           // UI是否正在处理上一帧
    std::atomic<bool> m_displayEnabled;     // 是否允许发布显示帧

    /* 以下抓拍请求状态全部由 m_snapshotMutex 保护。 */
    QMutex m_snapshotMutex;                 // 保护抓拍请求的互斥锁
    bool m_snapshotPending = false;         // 是否有待处理的抓拍请求
    /* 当前待处理抓拍的保存路径。 */
    QString m_snapshotOutputPath;

    /* DRM 描述符及四帧轮转显示缓冲池。 */
    int m_drmFd = -1;                       /* /dev/dri/card0 句柄 */
    std::vector<VideoFrame> m_framePool;    /* 显存内存池 (4帧) */
    /* 打开 DRM 主节点。 */

    bool initDrm();
    /* 分配并映射固定大小的 dumb buffer 池。 */
    bool allocateDumbPool();
    /* 解除映射并销毁全部 dumb buffer。 */
    void destroyDumbPool();
    /* 结束失败的抓拍请求。 */
    void failPendingSnapshot(const QString &reason);
    /* 调用方必须持有 m_snapshotMutex。 */
    void clearSnapshotRequestLocked();
};

#endif // VIDEOWORKER_H