#include "videodevice.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <utility>

/*
 * VideoDevice 只封装单路 V4L2 MPLANE/NV12 采集资源。
 * 缓冲区由驱动分配并 MMAP 到用户态，同时导出 DMA-BUF 供 RGA 直接读取。
 */
namespace {

constexpr unsigned int kCaptureBufferCount = 6;

} // namespace

/* 保存待打开的 V4L2 设备节点路径。 */
VideoDevice::VideoDevice(std::string devName)
    : devName(std::move(devName)) {
}

/* 停止采集并释放全部 V4L2、映射和 DMA-BUF 资源。 */
VideoDevice::~VideoDevice() {
    closeDevice();
}

/* 以非阻塞方式打开视频设备，帧就绪等待由上层 poll() 负责。 */
bool VideoDevice::openDevice() {
    if (fd >= 0)
        return true;

    fd = open(devName.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC, 0);
    if (fd == -1) {
        std::cerr << "[VideoDevice] Cannot open " << devName << ": "
                  << std::strerror(errno) << std::endl;
        return false;
    }

    std::cout << "[VideoDevice] Opened " << devName
              << " (fd=" << fd << ")" << std::endl;
    return true;
}

/* 初始化视频设备：查询能力、设置像素格式和分辨率 */
bool VideoDevice::initDevice() {
    /* 初始化流程要求设备已经打开，避免 ioctl() 落到无效描述符。 */
    if (fd < 0) {
        errno = EBADF;
        return false;
    }

    struct v4l2_capability cap;
    struct v4l2_format fmt;

    /* 1. 查询设备能力，确认节点支持当前采集方式 */
    if (ioctl(fd, VIDIOC_QUERYCAP, &cap) == -1) {
        std::cerr << "[VideoDevice] VIDIOC_QUERYCAP failed: "
                  << std::strerror(errno) << std::endl;
        return false;
    }

    const __u32 capabilities = (cap.capabilities & V4L2_CAP_DEVICE_CAPS)
                                   ? cap.device_caps
                                   : cap.capabilities;

    /* 同时兼容使用 device_caps 报告真实节点能力的 V4L2 驱动 */
    /* RK3588 ISP 采用 MPLANE（多平面 API）采集类型 */
    if (!(capabilities & V4L2_CAP_VIDEO_CAPTURE_MPLANE)) {
        std::cerr << "[VideoDevice] Multi-planar capture is not supported."
                  << std::endl;
        return false;
    }

    /* 2. 请求 4K NV12，并读取驱动最终接受的格式。 */
    memset(&fmt, 0, sizeof(fmt));

    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;  // 采用 MPLANE（多平面 API）采集类型

    /* 请求 4K NV12 格式。VIDIOC_S_FMT 返回后，fmt 中保存的是
     * 驱动实际接受的分辨率、像素格式、plane 数量和 stride。 */
    fmt.fmt.pix_mp.width = 3840;
    fmt.fmt.pix_mp.height = 2160;
    fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
    fmt.fmt.pix_mp.field = V4L2_FIELD_NONE;

    if (ioctl(fd, VIDIOC_S_FMT, &fmt) == -1) {
        std::cerr << "[VideoDevice] VIDIOC_S_FMT(NV12) failed: "
                  << std::strerror(errno) << std::endl;
        return false;
    }

    planeCount = fmt.fmt.pix_mp.num_planes;  // 内存平面：一帧图像的数据使用几块独立描述的内存缓冲区
    if (planeCount == 0 || planeCount > VIDEO_MAX_PLANES) {
        std::cerr << "[VideoDevice] Invalid plane count: " << planeCount
                  << std::endl;
        return false;
    }
    if (planeCount != 1) {
        std::cerr << "[VideoDevice] Unsupported NV12 plane count: "
                  << planeCount << std::endl;
        return false;
    }

    /* 驱动可能调整请求参数，RGA 输入链路要求最终格式仍为 NV12 */
    const __u32 actualPixelFormat = fmt.fmt.pix_mp.pixelformat;
    if (actualPixelFormat != V4L2_PIX_FMT_NV12) {
        std::cerr << "[VideoDevice] Driver did not accept NV12."
                  << std::endl;
        return false;
    }

    /* RGA 转换使用驱动返回的实际宽高和 stride。 */
    captureWidth = static_cast<int>(fmt.fmt.pix_mp.width);
    captureHeight = static_cast<int>(fmt.fmt.pix_mp.height);
    captureWidthStride = static_cast<int>(fmt.fmt.pix_mp.plane_fmt[0].bytesperline);
    if (captureWidthStride <= 0)
        captureWidthStride = captureWidth;

    std::cout << "[VideoDevice] Format: " << captureWidth << "x" << captureHeight
              << " (NV12)" << std::endl;

    return initMmap();
}

/* 申请缓冲区、内存映射、导出DMA-BUF */
bool VideoDevice::initMmap() {
    /* 防止在同一对象上重复申请并覆盖已经持有的映射。 */
    if (fd < 0 || buffers) {
        errno = EINVAL;
        return false;
    }

    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count = kCaptureBufferCount;    // 6
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    req.memory = V4L2_MEMORY_MMAP;

    /* 1. 请求缓冲区 */
    if (ioctl(fd, VIDIOC_REQBUFS, &req) == -1) {
        std::cerr << "[VideoDevice] VIDIOC_REQBUFS failed: "
                  << std::strerror(errno) << std::endl;
        return false;
    }
    if (req.count == 0) {
        std::cerr << "[VideoDevice] Driver returned zero capture buffers."
                  << std::endl;
        return false;
    }

    buffers = new CaptureBuffer[req.count];
    n_buffers = req.count;

    /*
     * 每个缓冲区都必须同时完成查询、映射和导出；中途失败时，
     * 已成功建立的资源由 closeDevice() 或析构函数统一回收。
     */
    for (unsigned int i = 0; i < req.count; ++i) {
        struct v4l2_buffer buf;
        struct v4l2_plane planes[VIDEO_MAX_PLANES];
        memset(&buf, 0, sizeof(buf));
        memset(&planes, 0, sizeof(planes));

        buf.type = req.type;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        buf.m.planes = planes;
        buf.length = planeCount;

        // 查询驱动已经分配好的某一块缓冲区的详细信息，为后续的 mmap() 内存映射做准备
        // 每块缓冲区实际分配了多大的内存？
        // 每块缓冲区对应的内存映射偏移量是多少？
        // 每块缓冲区现在处于什么状态？
        if (ioctl(fd, VIDIOC_QUERYBUF, &buf) == -1) {  
            std::cerr << "[VideoDevice] VIDIOC_QUERYBUF failed at index "
                      << i << ": " << std::strerror(errno) << std::endl;
            return false;
        }

        /* 当前链路按单 plane NV12 处理，映射 plane 0。 */
        size_t length = buf.m.planes[0].length;         // 映射多大的内存
        off_t offset = buf.m.planes[0].m.mem_offset;    // 映射哪一块内存

        /* MMAP 成功后再导出对应的 DMA-BUF。 */
        buffers[i].length = length; 
        buffers[i].start = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, offset);  // 内存映射，.start保存虚拟地址空间
        if (MAP_FAILED == buffers[i].start) {
            std::cerr << "[VideoDevice] mmap failed at index " << i
                      << ": " << std::strerror(errno) << std::endl;
            return false;
        }

        /* DMA-BUF 让 RGA 直接访问驱动缓冲区，省去 CPU 侧帧拷贝。 */
        struct v4l2_exportbuffer expbuf;
        memset(&expbuf, 0, sizeof(expbuf));
        expbuf.type = req.type;
        expbuf.index = i;
        expbuf.plane = 0;
        expbuf.flags = O_CLOEXEC;
        if (ioctl(fd, VIDIOC_EXPBUF, &expbuf) == 0) {   // 	给这块缓冲区导出一个可供 RGA 使用的 FD
            buffers[i].exportFd = expbuf.fd;
        } else {
            buffers[i].exportFd = -1;
            std::cerr << "[VideoDevice] VIDIOC_EXPBUF failed at index "
                      << i << ": " << std::strerror(errno) << std::endl;
            return false;
        }
    }
    return true;
}

/* 开始视频采集：将所有缓冲区入队并开启视频流 */
bool VideoDevice::startCapturing() {
    if (streaming)
        return true;
    if (fd < 0 || !buffers || n_buffers == 0) {
        errno = EINVAL;
        return false;
    }

    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;

    /* STREAMON 前必须把全部已申请缓冲区交给驱动填充。 */
    for (unsigned int i = 0; i < n_buffers; ++i) {
        struct v4l2_buffer buf;
        struct v4l2_plane planes[VIDEO_MAX_PLANES];
        memset(&buf, 0, sizeof(buf));
        memset(&planes, 0, sizeof(planes));

        buf.type = type;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        buf.m.planes = planes;
        buf.length = planeCount;

        // 入队，将缓冲区全部交给驱动
        if (ioctl(fd, VIDIOC_QBUF, &buf) == -1) {
            std::cerr << "[VideoDevice] Initial VIDIOC_QBUF failed at index "
                      << i << ": " << std::strerror(errno) << std::endl;
            return false;
        }
    }

    /* 启动摄像头，开启视频流 */
    if (ioctl(fd, VIDIOC_STREAMON, &type) == -1) {
        std::cerr << "[VideoDevice] VIDIOC_STREAMON failed: "
                  << std::strerror(errno) << std::endl;
        return false;
    }
    streaming = true;
    return true;
}

/* 从队列中取出一帧数据 (出队) */
bool VideoDevice::getFrame(int *dmaBufFd) {
    /* index!=-1 表示上一帧仍在用户态，禁止同时持有多个出队缓冲区。 */
    if (!dmaBufFd || !streaming || index != -1) {
        errno = EINVAL;
        return false;
    }

    struct v4l2_buffer buf;
    struct v4l2_plane planes[VIDEO_MAX_PLANES];
    memset(&buf, 0, sizeof(buf));
    memset(&planes, 0, sizeof(planes));

    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    buf.memory = V4L2_MEMORY_MMAP;
    buf.m.planes = planes;
    buf.length = planeCount;

    /* 非阻塞设备尚无完成帧时，VIDIOC_DQBUF 通过 errno 返回 EAGAIN。 */
    // 取出已经采集完成的缓冲区
    if (ioctl(fd, VIDIOC_DQBUF, &buf) == -1) {
        return false;
    }

    if (buf.index >= n_buffers) {
        std::cerr << "[VideoDevice] Driver returned invalid buffer index: "
                  << buf.index << std::endl;
        errno = EPROTO;
        return false;
    }

    index = static_cast<int>(buf.index);
    /* 只向调用方返回 RGA 所需的 DMA-BUF FD，缓冲区资源仍归本对象管理。 */
    *dmaBufFd = buffers[index].exportFd;

    return true;
}

/* 将缓冲区放回队列 (入队) */
bool VideoDevice::releaseFrame() {
    if (fd < 0 || index == -1) {
        errno = EINVAL;
        return false;
    }

    struct v4l2_buffer buf;
    struct v4l2_plane planes[VIDEO_MAX_PLANES];
    memset(&buf, 0, sizeof(buf));
    memset(&planes, 0, sizeof(planes));

    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    buf.memory = V4L2_MEMORY_MMAP;
    buf.index = index;
    buf.m.planes = planes;
    buf.length = planeCount;

    /* QBUF 成功后清除在外索引；失败时保留当前索引供错误处理。 */
    // 将 Buffer 重新归还给驱动
    if (ioctl(fd, VIDIOC_QBUF, &buf) == -1) {
        return false;
    }
    index = -1;
    return true;
}

/* 停止视频采集 */
bool VideoDevice::stopCapturing() {
    if (!streaming)
        return true;
    if (fd == -1) {
        streaming = false;
        return true;
    }

    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    if (ioctl(fd, VIDIOC_STREAMOFF, &type) == -1)
        return false;

    streaming = false;
    index = -1;
    return true;
}

/* 关闭设备：释放内存映射和文件描述符 */
void VideoDevice::closeDevice() {
    /* 解除映射前先尝试 STREAMOFF，按 V4L2 正常关闭顺序停止驱动访问队列。 */
    if (streaming)
        stopCapturing();

    if (buffers) {
        /* 每个 DMA-BUF FD 都是 VIDIOC_EXPBUF 创建的独立引用。 */
        for (unsigned int i = 0; i < n_buffers; ++i) {
            if (buffers[i].start && buffers[i].start != MAP_FAILED) {
                munmap(buffers[i].start, buffers[i].length);
                buffers[i].start = nullptr;
            }
            if (buffers[i].exportFd >= 0) {
                close(buffers[i].exportFd);
                buffers[i].exportFd = -1;
            }
        }
        delete[] buffers;
        buffers = nullptr;
    }
    if (fd != -1) {
        close(fd);
        fd = -1;
    }

    index = -1;
    n_buffers = 0;
    captureWidth = 0;
    captureHeight = 0;
    captureWidthStride = 0;
    streaming = false;
}