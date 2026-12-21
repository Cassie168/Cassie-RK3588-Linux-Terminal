#ifndef VIDEODEVICE_H
#define VIDEODEVICE_H

#include <cstddef>
#include <string>

#include <linux/videodev2.h>

/**
 * @class VideoDevice
 * @brief V4L2 视频设备封装类 - 负责摄像头采集的底层操作
 *
 * @details
 * VideoDevice 封装了 V4L2 (Video for Linux 2) 核心接口：
 *      - 设备打开与初始化
 *      - 像素格式设置 (NV12 4K)
 *      - 内存映射 (MMAP)
 *      - DMA-BUF 导出 (零拷贝关键)
 *      - 视频流控制 (START/STOP)
 *
 * @note 默认配置: /dev/video22, 3840x2160 NV12
 */
class VideoDevice {
  public:
    /* 构造函数
     * @param devName 设备节点路径，如 /dev/video22 */
    explicit VideoDevice(std::string devName);

    /* 停止采集并释放本对象持有的映射和文件描述符。 */
    ~VideoDevice();

    VideoDevice(const VideoDevice &) = delete;
    VideoDevice &operator=(const VideoDevice &) = delete;

    /* 以非阻塞方式打开摄像头设备 */
    bool openDevice();

    /* 查询能力、设置4K NV12格式 */
    bool initDevice();

    /* 	申请缓冲区、内存映射、导出DMA-BUF */
    bool initMmap();

    /* 全部缓冲区入队、开启视频流 */
    bool startCapturing();

    /* 	DQBUF取帧，返回DMA-BUF FD */
    bool getFrame(int *dmaBufFd);

    /* 	QBUF归还缓冲区 */
    bool releaseFrame();

    /*	停止视频流 */
    bool stopCapturing();

    /* 解除映射、关闭文件描述符 */
    void closeDevice();

    /* 返回供 poll() 监听的 V4L2 设备描述符。 */
    int getFd() const { return fd; }

    /* 返回驱动实际协商的采集宽度。 */
    int getWidth() const { return captureWidth; }

    /* 返回驱动实际协商的采集高度。 */
    int getHeight() const { return captureHeight; }

    /* 返回 RGA 读取源图像时使用的像素步幅。 */
    int getWidthStride() const { return captureWidthStride; }

  private:
    /* 一块 V4L2 MMAP 缓冲区及其导出的 DMA-BUF FD */
    struct CaptureBuffer {
        void *start = nullptr;      // 缓冲区映射到用户空间后的虚拟地址
        std::size_t length = 0;
        int exportFd = -1;          // 导出的 DMA-BUF 文件描述符
    };

    CaptureBuffer *buffers = nullptr;   // 缓冲区信息数组
    unsigned int n_buffers = 0;         // 缓冲区数量
    int index = -1;                     // 当前已经取出的缓冲区编号

    std::string devName; /* 设备节点路径 */
    int fd = -1;         /* 设备文件描述符 */

    /* 当前链路采用单 plane NV12，多 plane 格式在初始化阶段返回失败。 */
    unsigned int planeCount = 1;

    /* 以下参数均以 VIDIOC_S_FMT 返回值为准。 */
    int captureWidth = 0;
    int captureHeight = 0;
    int captureWidthStride = 0;
    bool streaming = false; /* STREAMON 已成功且尚未 STREAMOFF */
};

#endif // VIDEODEVICE_H